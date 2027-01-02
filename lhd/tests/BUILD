# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

# lhd kernel tests:
#  - trivial_net: the //tools:lhd.bzl ruleset driving `lhd compile verilog`
#    as a hermetic genrule action.
#  - lhd_flow-<in>-to-<out>: the kind matrix on the inou/prp/tests/equiv
#    trivial_if pyrope/verilog golden pair. pyrope->ln and pyrope->lg are the
#    prep steps of the ln:/lg: input cells and of lhd_equiv_test; the
#    verilog->lg, ln->lg, ln->verilog and lg->verilog cells are legs of
#    lhd_equiv_test, which also LEC-proves them. Supported
#    cells run the flow and validate the artifact; the rest lock the
#    documented `unsupported` v0 contract. verilog/pyrope inputs emit
#    lnast/pyrope as --emit-dir (variable cardinality); lgraph is always the
#    lgdb directory blob.
#  - lhd_equiv_test: prp->ln->lg->v1, prp->lg->v2, verilog0->lg->v3, then
#    LEC of each against the golden verilog0.


load("//tools:regression.bzl", "cc_test", "py_test", "sh_test")
load("//tools:copt_default.bzl", "COPTS")
load("//tools:lhd.bzl", "lhd_verilog")
load("@rules_cc//cc:defs.bzl", "cc_binary")

# The technology mappers `lhd synth --set synth.mapper=` / `lhd pass <mapper>`
# select. Every script below asserts mapper-agnostic behavior (equivalence,
# netlist shape, option handling, incremental reuse), so ONE script covers both
# through the MAPPER env var; the abc targets keep their historical names and
# the `_bsyn` twins run the native one. ABC-internal claims (flow strings, GENLIB,
# abc.rc aliases, the boundary re-refinement count) stay gated inside the
# scripts -- see the `if [ "$MAPPER" = abc ]` blocks.
_MAPPERS = [
    ("", "abc"),
    ("_bsyn", "bsyn"),
]

sh_test(
    name = "lhd_synth_instances_smoke",
    srcs = ["lhd_synth_instances_smoke.py"],
    data = [
        "//inou/prp:abc_tests",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_synth_instance_colors_smoke",
    srcs = ["lhd_synth_instances_smoke.py"],
    args = ["occurrences"],
    data = [
        "//inou/prp:abc_tests",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_yosys_runfiles_smoke",
    srcs = ["lhd_yosys_runfiles_smoke.sh"],
    data = [
        "//inou/yosys:inou_yosys_scripts",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_comb_blocks_test",
    size = "large",
    srcs = ["lhd_comb_blocks_test.sh"],
    data = ["//lhd"],
)

lhd_verilog(
    name = "trivial_net",
    srcs = ["trivial.v"],
    out = "trivial.gen.v",
    top = "trivial",
)

_FLOW_DATA = [
    "mapped_cells.py",
    "//lhd",
    "//inou/prp:equiv_tests",
    "//inou/yosys:scripts",
]

# (input kind, output kind, expectation). ln: = Forest save dir (LNAST
# units), lg: = GraphLibrary save dir (LGraphs).
_FLOWS = [
    ("pyrope", "verilog", "pass"),
    ("pyrope", "pyrope", "pass"),
    ("verilog", "verilog", "pass"),
    ("verilog", "pyrope", "pass"),  # native Slang retains LNAST
    ("verilog", "ln", "pass"),  # native Slang elaborates to LNAST
    ("ln", "pyrope", "pass"),
    ("ln", "ln", "pass"),
    ("lg", "pyrope", "unsupported"),  # no LGraph -> LNAST decompiler
    ("lg", "ln", "unsupported"),  # no LGraph -> LNAST decompiler
    ("lg", "lg", "pass"),
]

[
    sh_test(
        name = "lhd_flow-{}-to-{}".format(in_kind, out_kind),
        srcs = ["lhd_flow_test.sh"],
        args = [
            in_kind,
            out_kind,
            expect,
        ],
        data = _FLOW_DATA,
    )
    for (in_kind, out_kind, expect) in _FLOWS
]

sh_test(
    name = "lhd_equiv_test",
    size = "large",
    srcs = ["lhd_equiv_test.sh"],
    data = _FLOW_DATA,
)

# pass.bitfuzz tripwires: strip the per-pin bits/sign annotations, re-infer,
# and require LEC to PROVE the fuzzed netlist equivalent to the baseline for
# one pinned design per defect class the first sweeps found. Guards the width
# contract ("bits are derived metadata; narrowing is an explicit cell") against
# every future pass that touches the annotations. See todo_bitfuzz.md.
sh_test(
    name = "bitfuzz_tripwires_test",
    size = "large",
    srcs = ["bitfuzz_tripwires_test.sh"],
    data = _FLOW_DATA,
)

# EMITTED-WIDTH SCOREBOARD: sum the declared bits of every port/net in the
# emitted Verilog for a pinned design list and compare against a golden table.
# Width inflation is always CORRECT (an extra bit never changes behaviour), so
# neither debug_check_pin_hint nor `lhd lec` can see it -- a pinned number is
# the only way an always-legal regression gets caught. Regenerate the table
# with UPDATE_GOLDEN=1.
sh_test(
    name = "width_scoreboard_test",
    size = "medium",
    srcs = ["width_scoreboard_test.sh"],
    data = _FLOW_DATA + ["width_scoreboard_golden.txt"],
)

# `lhd lec` as the single equivalence command: verilog inputs (slang default +
# explicit Yosys-to-lg frontend comparison), the default solver, and the retired `check`
# command's migration error.
sh_test(
    name = "lhd_lec_verilog_test",
    size = "large",
    srcs = ["lhd_lec_verilog_test.sh"],
    data = _FLOW_DATA + glob(["merge_demo/*"]) + ["//inou/prp:abc_tests"],
)

sh_test(
    name = "lhd_scan_test",
    srcs = ["lhd_scan_test.sh"],
    data = _FLOW_DATA + ["scan_imports.prp"],
)

sh_test(
    name = "lhd_compile_cache_test",
    size = "large",
    srcs = ["lhd_compile_cache_test.sh"],
    data = [
        "//inou/prp:abc_tests",
        "//lhd",
    ],
)

# H5 warm==cold over a PARTIAL compile-cache restore: a child that
# pass.legalize inlined into a live (dirty) parent runs live too, so the parent
# inlines the same pre-final body a cold compile does (dino bug1 regression).
sh_test(
    name = "lhd_compile_cache_inline_test",
    srcs = ["lhd_compile_cache_inline_test.sh"],
    data = ["//lhd"],
)

# A parameterized type alias is expanded in the importer from the exporter's
# source: an exporter-only edit must invalidate the importer's cached unit.
sh_test(
    name = "lhd_compile_cache_type_alias_test",
    srcs = ["lhd_compile_cache_type_alias_test.sh"],
    data = ["//lhd"],
)

# A callee's minted `clear` depends on its caller's binders, so a
# caller-side `clear=` edit must re-lower the unchanged cached callee.
sh_test(
    name = "lhd_compile_cache_clear_test",
    srcs = ["lhd_compile_cache_clear_test.sh"],
    data = ["//lhd"],
)

# A callee's activation ABI (`__valid`, a pipe's stage valid
# taps) depends on whether a caller calls it under an `if`, so an importer's
# uncond <-> cond edit must re-lower the unchanged cached callee.
sh_test(
    name = "lhd_compile_cache_activation_test",
    srcs = ["lhd_compile_cache_activation_test.sh"],
    data = ["//lhd"],
)

# A hidden `<root>__valid` port depends on the callers' demand and
# the callee's body, so an edit on either side must re-lower the other side.
sh_test(
    name = "lhd_compile_cache_valid_port_test",
    srcs = ["lhd_compile_cache_valid_port_test.sh"],
    data = ["//lhd"],
)

# A caller the --top never reaches does not change the top's ports.
sh_test(
    name = "valid_port_top_test",
    srcs = ["valid_port_top_test.sh"],
    data = ["//lhd"],
)

# A dirty caller can re-enter an unchanged mod whose generic GraphIO was
# retired after constant specialization in the cached generation.
sh_test(
    name = "lhd_compile_cache_specialized_smoke",
    srcs = ["lhd_compile_cache_specialized_smoke.sh"],
    data = ["//lhd"],
)

# `lhd sim` runtime test-parameter flags: each `test name(params)` parameter is a
# `+<name>=VALUE` flag on the generated driver (+ `--seed`/`--help`/validating
# parsers); unsafe/reserved parameter names are rejected with a clear message,
# and `--seed` must be numeric. Drives only `lhd sim --setup-only` (no nested
# bazel / host compiler), asserting on the generated driver source + diagnostics.
sh_test(
    name = "lhd_sim_args_test",
    srcs = ["lhd_sim_args_test.sh"],
    data = ["//lhd"],
)

# sim.init_zero supplies a power-on zero only to state with neither an explicit
# initializer nor a reset; declared initial/reset values remain unchanged. The
# same generated driver supports both choices, including --run-only.
# A failed --setup-only leaves no stale driver; --run-only reports its error.
sh_test(
    name = "lhd_sim_setup_failure_test",
    size = "small",
    srcs = ["lhd_sim_setup_failure_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "lhd_sim_init_zero_test",
    size = "large",
    srcs = ["lhd_sim_init_zero_test.sh"],
    data = ["//lhd"],
)

# The occurrence-wide color planner may refine a child packed-input read to one
# lane of its caller's concat. A constant lane is not a bindable Value_use, so
# its slice coordinates must stay absolute on the original packed carrier.
sh_test(
    name = "lhd_sim_packed_child_input_test",
    size = "large",
    srcs = ["lhd_sim_packed_child_input_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "compile_concat_lane_bypass_test",
    size = "small",
    srcs = ["compile_concat_lane_bypass_test.sh"],
    data = ["//lhd"],
    env = {"LHD": "lhd/lhd"},
)

# `inst has "port"` in a test block is a compile-time constant: one testbench drives a Pyrope DUT with an extra
# port, one without it, and a Verilog lg: library without it; the arm reading the port exists only where it does.
sh_test(
    name = "lhd_sim_has_port_test",
    size = "large",
    srcs = ["lhd_sim_has_port_test.sh"],
    data = ["//lhd"],
)

# Two imported units (and the testbench itself) that each define `pub comb top`:
# the sim driver must bind every import to its own unit's class, not collapse
# them onto the shared entity name and compare a module with itself.
sh_test(
    name = "lhd_sim_import_same_entity_test",
    size = "large",
    srcs = ["lhd_sim_import_same_entity_test.sh"],
    data = ["//lhd"],
)

# Incremental compile + sim: a default-specialization partial restore must simulate the edited sibling.
sh_test(
    name = "lhd_sim_incremental_test_identity",
    srcs = ["lhd_sim_incremental_test.sh"],
    data = ["//lhd"],
    env_inherit = ["PATH"],
)

# One target per fixture and part. The `oracles` part also checks the LEC proof and, with LHD_EXTERNAL_SIM=1 (see
# AGENTS.md), the external Verilator twin.
_ROUNDTRIP_CASES = [
    "latch_window",
    "cache_control",
    "cache_control_bundle",
    "array_copy",
    "bundle_link",
    "partial_pipeline",
    "function_accumulate",
    "packed_bulk_override",
    "next_state_memory",
    "data_latch_edges",
    "gated_latch_pair",
]

[
    sh_test(
        name = "sim_rtl_roundtrip_" + case + "_" + part,
        size = "small",
        srcs = ["sim_rtl_roundtrip.py"],
        args = [
            "--case",
            case,
            "--part",
            part,
        ],
        data = ["//lhd"],
    )
    for case in _ROUNDTRIP_CASES
    for part in [
        "verilog",
        "pyrope",
        "oracles",
    ]
]

[
    test_suite(
        name = "sim_rtl_roundtrip_" + case,
        tests = [
            ":sim_rtl_roundtrip_" + case + "_" + part
            for part in [
                "verilog",
                "pyrope",
                "oracles",
            ]
        ],
    )
    for case in _ROUNDTRIP_CASES
]

test_suite(
    name = "sim_rtl_roundtrip",
    tests = ["sim_rtl_roundtrip_" + case for case in _ROUNDTRIP_CASES],
)

sh_test(
    name = "lhd_sim_explicit_clock_edges",
    size = "small",
    srcs = ["lhd_sim_explicit_clock_edges.sh"],
    data = [
        "//inou/prp:tests/sim/flop_sim_negedge_sole_clock.prp",
        "//lhd",
    ],
)

# The Verilog twin of flop_sim_negedge_sole_clock (the original two-port
# pclk/rclk form: same flops, latch and assertions).
sh_test(
    name = "lhd_sim_explicit_clock_edges_v",
    size = "small",
    srcs = ["lhd_sim_explicit_clock_edges.sh"],
    data = [
        "sim_negsole_standin.v",
        "sim_negsole_standin_tb.prp",
        "//lhd",
    ],
    env = {"NEGSOLE": "verilog"},
)

# `lhd sim` VCD clock/reset waveforms + the `tick clocks=(name=ratio)
# resets=(name=ticks)` clause: the generated DUT body traces a toggling clock + a
# reset window, drives the reset port functionally, and advances the period
# counter independent of VCD; the driver configures the ratio/window; >1 clock or
# reset is rejected. Drives only `lhd sim --setup-only` (no nested bazel / host
# compiler), asserting on the generated sim body + driver source + diagnostics.
sh_test(
    name = "lhd_sim_clock_reset_test",
    srcs = ["lhd_sim_clock_reset_test.sh"],
    data = ["//lhd"],
)

# `lhd sim` single fast run path + `--list-tests`: `--list-tests` emits the dotted
# test names + parameters as JSON (a pure parse, no build); `--setup-only`
# generates ONE driver (drv.cpp) holding every `test` block with the registry +
# embedded JSON + `--test`/`--seed` flags; `--set sim.vcd=true` resets the VCD
# timeline per test. Runtime checks host-compile and run using declared dependencies
# (binary `--list-tests` == `lhd sim --list-tests`, `--test` selection, two-test
# VCD run produces both .vcd without crashing).
sh_test(
    name = "lhd_sim_list_tests_test",
    srcs = ["lhd_sim_list_tests_test.sh"],
    data = ["//lhd"],
)

# `lhd sim` takes ln:/lg: IR inputs like `lhd compile` does, so a design compiled
# once simulates without re-reading its sources: the positionals route through the
# shared route_positional (an lg:DIR used to be swallowed as the TEST NAME), the
# absorbed lg: library joins the DESIGN so the DUT body is actually emitted, and a
# slang `--top X --emit-dir ln:` publishes the whole forest (it used to drop every
# module X instantiates, leaving an ln: dir that could not be linked). Structural
# checks and runtime checks use declared dependencies; the test runs
# both IR forms and the plain two-source baseline and requires the same verdict.
[
sh_test(
    name = "lhd_sim_ir_inputs_test_" + part,
    args = [part],
    srcs = ["lhd_sim_ir_inputs_test.sh"],
    data = ["//lhd"],
)

    for part in ["routing", "diagnostics", "hierarchy", "source", "lg", "ln"]
]

test_suite(
    name = "lhd_sim_ir_inputs_test",
    tests = [":lhd_sim_ir_inputs_test_" + part for part in ["routing", "diagnostics", "hierarchy", "source", "lg", "ln"]],
)
# `lhd sim` structured + LOCATED assert failures: a failed `assert` prints the
# source location (prp:line), the cycle (the `clock` value, which survives the
# tick loop), and both operand VALUES of a top-level comparison (a literal operand
# prints only its source); `lhd sim --result-json` enriches the result envelope
# with a per-test {test,status,cycle,failing_assert,prp_file,line,msg} array. The
# structural and runtime checks verify the located stdout and result array.
sh_test(
    name = "lhd_sim_located_assert_test",
    srcs = ["lhd_sim_located_assert_test.sh"],
    data = ["//lhd"],
)

# `lhd sim` through the LLVM testbench flow: no generated C++, native checkpoints and
# restart, and VCD replay over checkpoints.
sh_test(
    name = "lhd_sim_llvm_tb_test",
    srcs = ["lhd_sim_llvm_tb_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "lhd_sim_print_args_test",
    srcs = ["lhd_sim_print_args_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "lhd_sim_observe_test",
    srcs = ["lhd_sim_observe_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "lhd_sim_print_pool_test",
    srcs = ["lhd_sim_print_pool_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "lhd_sim_restart_pre_read_test",
    srcs = ["lhd_sim_restart_pre_read_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "lhd_sim_events_test",
    srcs = ["lhd_sim_events_test.sh"],
    data = [
        "lhd_sim_restart_pre_read_test.sh",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_sim_restore_from_test",
    srcs = ["lhd_sim_restore_from_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "lhd_sim_restart_from_test",
    srcs = ["lhd_sim_restart_from_test.sh"],
    data = ["//lhd"],
)

# Hierarchical VCD (one writer shared down the sub-instance tree, nested $scope
# per instance, sub io+flops traced) + the `sim.vcdfakedelay` style knob (default:
# X settle window after each edge; false: plain edge-aligned updates) + the real
# `clock` label through a flopless pass-through wrapper (the lecfail dut-pair
# shape). Structural checks run hermetically; runtime checks use declared dependencies.
test_suite(
    name = "lhd_sim_vcd_hier_test",
    tests = [
        ":lhd_sim_vcd_hier_instances_test",
    ],
)

sh_test(
    name = "lhd_sim_vcd_hier_instances_test",
    srcs = ["lhd_sim_vcd_hier_test.sh"],
    args = ["instances"],
    data = ["//lhd"],
)

# `lhd pass color <alg>` colors a flat top, `lhd pass
# partition` rebuilds it as one-module-per-region + a new top, and the
# partitioned Verilog is LEC-equivalent to the original (acyclic + synth).
sh_test(
    name = "lhd_partition_test",
    size = "large",
    srcs = ["lhd_partition_test.sh"],
    data = _FLOW_DATA + ["part_flat.v"],
)

# `lhd pass semdiff` structurally matches two lg: libraries (marks the
# `match` attribute), the diff is greppable (tool grep match=0 / -v) and
# visualizable (tool diff --match); covers commutative full-match, an isolated
# difference, the matching_names flop anchor, and id_granularity=region.
sh_test(
    name = "lhd_semdiff_test",
    size = "large",
    srcs = ["lhd_semdiff_test.sh"],
    data = ["//lhd"],
)

# A refuted assert/assume/Hotmux one-hotness is recorded as a build
# error (exit != 0) but the compile CONTINUES so cgen still emits the design
# with the failing check kept as a runtime check (never elided / optimized).
# Clocks and resets bind BY TYPE (docs 04b): the emitted Verilog's per-register
# clock and reset nets, a minted child clock bound by name, and the raw
# (never inverted) reset auto-wire.
sh_test(
    name = "clkrst_binding_test",
    srcs = ["clkrst_binding_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "lhd_formal_fail_test",
    size = "large",
    srcs = ["lhd_formal_fail_test.sh"],
    data = ["//lhd"],
)

# `lhd formal verify` — single-design assert/assume BMC on the
# pass/lec engine: per-assert bounded-proven / refuted-at-cycle-with-trace
# verdict table, assume-as-disclosed-constraint, per-obligation timeout
# isolation and unconditional UNKNOWN failure, formal.*/lec.* knob aliases, `formal lec` alias.
[
sh_test(
    name = "lhd_formal_verify_" + part + "_test",
    args = [part],
    size = "large",
    srcs = ["lhd_formal_verify_test.sh"],
    data = ["//lhd"],
)

    for part in ["core", "budget", "guards", "struct"]
]

test_suite(
    name = "lhd_formal_verify_test",
    tests = [":lhd_formal_verify_" + part + "_test" for part in ["core", "budget", "guards", "struct"]],
)
# `lhd formal verify` test-unit face: a `formal` block is an INDEPENDENT test, so
# it enumerates and selects exactly like a sim `test`. `--list-tests` is a pure
# parse of the blocks -> JSON in sim's envelope (no design load, no solver — it
# works against a design that does not even compile) or a human listing in pretty
# mode; a lone non-path positional selects one block (anywhere among the
# positionals, glob accepted) through the same filter --formal drives; the two
# spellings together are a usage error; and a selector that matches nothing FAILS
# rather than silently proving only the design's own obligations.
sh_test(
    name = "lhd_formal_list_tests_test",
    size = "large",
    srcs = ["lhd_formal_list_tests_test.sh"],
    data = ["//lhd"],
)

# Goals of the formal contracts: tokens (stage/order/tag), requires/ensures,
# protocols and helper blocks, each on a correct and on a broken design.
sh_test(
    name = "lhd_formal_contracts_test",
    size = "large",
    srcs = ["lhd_formal_contracts_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "lhd_formal_token_test",
    srcs = ["lhd_formal_token_test.sh"],
    data = ["//lhd"],
)

# An `order` hop counts its tokens and follows one of them: deep FIFOs pass,
# `max` is a claim, and a dropped, repeated or reordered token is refuted.
sh_test(
    name = "lhd_formal_token_count_test",
    size = "large",
    srcs = ["lhd_formal_token_count_test.sh"],
    data = ["//lhd"],
)

# Tokens by identity: lanes (several tokens at one point) and fork/join.
sh_test(
    name = "lhd_formal_token_fork_test",
    size = "large",
    srcs = ["lhd_formal_token_fork_test.sh"],
    data = ["//lhd"],
)

# State written early and rolled back: a renamed register file with a branch
# kill, and copies that leak a killed write, share a register or let a killed
# instruction go on.
sh_test(
    name = "lhd_formal_token_early_test",
    size = "large",
    srcs = ["lhd_formal_token_early_test.sh"],
    data = ["//lhd"],
)

# Tokens by identity and age: a `kill` that takes the youngest tokens, counted;
# an `order` hop after a `tag` hop kept as a map by tag; each token's status.
sh_test(
    name = "lhd_formal_token_kill_test",
    size = "large",
    srcs = ["lhd_formal_token_kill_test.sh"],
    data = ["//lhd"],
)

# `capacity` without `max` and without helper facts: the facts the goals mode
# proposes, kept when proven.
sh_test(
    name = "lhd_formal_token_capacity_test",
    size = "large",
    srcs = ["lhd_formal_token_capacity_test.sh"],
    data = ["//lhd"],
)

# Lanes next to `stage` hops, tokens that cross a hop in the cycle they enter,
# `stable` and `when` with lanes, children of several points, a join at a later
# point, and a forked token with lanes.
sh_test(
    name = "lhd_formal_token_lanes_test",
    size = "large",
    srcs = ["lhd_formal_token_lanes_test.sh"],
    data = ["//lhd"],
)

# State written early on `order` hops, and in two arrays.
sh_test(
    name = "lhd_formal_token_rollback_test",
    size = "large",
    srcs = ["lhd_formal_token_rollback_test.sh"],
    data = ["//lhd"],
)

# Second part: claims that read state, `kill`, clauses of a `pipe`, fluid ports
# as points, and the home check.
sh_test(
    name = "lhd_formal_contracts_state_test",
    size = "large",
    srcs = ["lhd_formal_contracts_state_test.sh"],
    data = ["//lhd"],
)

# Contracts across units: closed units, tokens of a child, the sign-off run with
# its waivers, the goals in Lean, and contract goals in a build.
sh_test(
    name = "lhd_formal_contracts_units_test",
    size = "large",
    srcs = ["lhd_formal_contracts_units_test.sh"],
    data = ["//lhd"],
)

# One model for proofs and simulation: a counterexample replays the same on the
# exported unit's routes, from the solver's start state, a broken copy is
# caught, and a sign-off compares the routes on random inputs. The Lean routes
# run when LEAN_PATH names the build of formal/lean and LEAN its `lean`
# (passed through from the environment); without them only lhd sim runs and
# the test says SKIP for the others.
sh_test(
    name = "lhd_formal_replay_test",
    size = "large",
    srcs = ["lhd_formal_replay_test.sh"],
    data = ["//lhd"],
    env_inherit = [
        "LEAN_PATH",
        "LEAN",
    ],
)

# A randomized differential test of the encodings: generated units with
# contracts, every counterexample replayed on every route, and a control that
# breaks one route. LEAN_PATH and LEAN as above.
sh_test(
    name = "lhd_formal_replay_fuzz_test",
    size = "large",
    srcs = ["lhd_formal_replay_fuzz_test.sh"],
    shard_count = 8,  # two units each: a shard stays under the 300 s test timeout
    data = ["//lhd"],
    env_inherit = [
        "LEAN_PATH",
        "LEAN",
    ],
)

# `formal.refines`: an inserted elastic stage refines, a reordering buffer does
# not, and an early take inside an arbiter changes the winner.
sh_test(
    name = "lhd_formal_refines_test",
    size = "large",
    srcs = ["lhd_formal_refines_test.sh"],
    data = ["//lhd"],
)

# `formal.refines` beyond plain streams: a bounded response, tokens that leave
# by tag, drop, beats and when points, a token made inside the unit, and the
# caller compared with the old unit by the run (formal.refines_context).
sh_test(
    name = "lhd_formal_refines_more_test",
    size = "large",
    srcs = ["lhd_formal_refines_more_test.sh"],
    data = ["//lhd"],
)

# `formal.refines` on a point that mixes inputs and outputs and on fluid ports:
# an inserted stage proves, a reordering or a changed value is refuted.
sh_test(
    name = "lhd_formal_refines_ports_test",
    size = "large",
    srcs = ["lhd_formal_refines_ports_test.sh"],
    data = ["//lhd"],
)

# `past(x, n)` in a formal block: the first temporal operator. History is
# resolved by the ENGINE indexing the unroll (Monitor::Bind::delay), so the
# monitor stays combinational and the "property holds STATE" refusal must not
# fire; cycles without enough history behind them are skipped and DISCLOSED.
sh_test(
    name = "lhd_formal_past_test",
    size = "large",
    srcs = ["lhd_formal_past_test.sh"],
    data = ["//lhd"],
)

# SystemVerilog `$past`/`$rose`/`$fell`/`$stable`/`$changed` in DESIGN source.
# History is a real flop chain in the DESIGN (declared before the body, updated
# after it, deepest stage first), not a monitor-side trick -- a flop inside a
# combinational monitor would be a fresh free symbol per step. The depth-2 case
# is what catches a chain that shifts twice in a cycle or lands one stage short.
test_suite(
    name = "lhd_sv_past_test",
    tests = [
        ":lhd_sv_past_history_test",
        ":lhd_sv_past_edges_test",
        ":lhd_sv_past_refusals_test",
    ],
)

[
    sh_test(
        name = "lhd_sv_past_history_" + part + "_test",
        size = "medium",
        srcs = ["lhd_sv_past_test.sh"],
        args = ["history_" + part],
        data = ["//lhd"],
    )
    for part in ["basic", "multi"]
]

test_suite(
    name = "lhd_sv_past_history_test",
    tests = [":lhd_sv_past_history_" + part + "_test" for part in ["basic", "multi"]],
)
sh_test(
    name = "lhd_sv_past_edges_test",
    size = "medium",
    srcs = ["lhd_sv_past_test.sh"],
    args = ["edges"],
    data = ["//lhd"],
)

sh_test(
    name = "lhd_sv_past_refusals_test",
    size = "medium",
    srcs = ["lhd_sv_past_test.sh"],
    args = ["refusals"],
    data = ["//lhd"],
)

# WINDOWED temporal operators: SVA's `##[m:n]`. The window looks FORWARD from
# the anchor cycle, which the engine (backward-indexing only) supports by
# RETIMING the statement, so the monitor stays combinational here too. The
# directional claims in this test hold one way and refute the other, which is
# what catches a window read backwards or off by one.
# Keep all temporal-window checks while each independent group fits the
# per-test runtime budget. Direct script invocation still runs both groups.
[
    sh_test(
        name = "lhd_formal_window_%s_test" % group,
        size = "large",
        srcs = ["lhd_formal_window_test.sh"],
        args = [group],
        data = ["//lhd"],
    )
    for group in ["behavior", "diagnostics"]
]

test_suite(
    name = "lhd_formal_window_test",
    tests = [":lhd_formal_window_behavior_test", ":lhd_formal_window_diagnostics_test"],
)

# SystemVerilog IMMEDIATE assert/assume become design obligations (the same
# LNAST cassert -> fproperty path a Pyrope `assert` takes). These used to be
# dropped silently, so a design whose properties are all immediate asserts
# verified as "no obligations found" -- proving nothing at exit 0.
# The end-of-run tally: counts by kind and by verdict.
sh_test(
    name = "lhd_formal_summary_test",
    size = "large",
    srcs = ["lhd_formal_summary_test.sh"],
    data = ["//lhd"],
)

# `disable iff (d)` discharges the property while d holds, so the obligation is
# `d || prop`. It used to be lowered as `!d || prop` -- the inverse -- which
# checked a property ONLY during its disable window: loud false refutations one
# way, silent vacuous passes the other.
sh_test(
    name = "lhd_sv_disable_iff_test",
    size = "large",
    srcs = ["lhd_sv_disable_iff_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "lhd_sv_immediate_assert_test",
    size = "large",
    srcs = ["lhd_sv_immediate_assert_test.sh"],
    data = ["//lhd"],
)

# F3: `lhd formal verify` under the engine=auto portfolio — the
# induction-first strategy promotes a deep-state invariant to UNBOUNDED, the
# per-obligation merge takes bmc-first's deep reachable refute, and auto never
# regresses a bmc verdict.
sh_test(
    name = "lhd_formal_portfolio_test",
    size = "large",
    srcs = ["lhd_formal_portfolio_test.sh"],
    data = ["//lhd"],
)

# pass.formal mode=normal rebased onto the shared BMC-from-reset +
# 1-induction engine — the stateful verdict ladder (inductive->elide, reachable
# refute->hard error, out-of-budget->deferred) and the deterministic rlimit budget.
sh_test(
    name = "lhd_formal_rebase_test",
    size = "large",
    srcs = ["lhd_formal_rebase_test.sh"],
    data = ["//lhd"],
)

# post-V1 verify knobs: the TOTAL solver-time budget (budget_mode=wall), the
# minetimeout timeout-core diagnosis (names the toxic obligation subset), and the
# per-flop induction reset guard (unbounded proof for a true twin invariant, still
# REFUTED for an unequal-reset twin — the guard never manufactures a proof).
sh_test(
    name = "lhd_formal_budget_mine_test",
    size = "large",
    srcs = ["lhd_formal_budget_mine_test.sh"],
    data = ["//lhd"],
)

# P3 invariant mining: a stuck run mines the tight inductive range bound of the
# counter in the hard obligation's cone, emits it as a paste-ready formal block
# (formal_mined.prp) + report mined[] records, the round-trip re-proves it
# (P1 prove-then-use), and a design edit that falsifies it REFUTES loudly.
sh_test(
    name = "lhd_formal_mine_test",
    size = "large",
    srcs = ["lhd_formal_mine_test.sh"],
    data = ["//lhd"],
)

# The induction step reads past(x, n) from n frames back, as the BMC unroll
# does; reading the current frame proved a toggling register frozen.
sh_test(
    name = "lhd_formal_past_induction_test",
    srcs = ["lhd_formal_past_induction_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# Per-property cone cache: a formal block whose cone did not change keeps its
# proof across edits on one --workdir; a changed cone is re-proved.
sh_test(
    name = "lhd_formal_cone_cache_test",
    srcs = ["lhd_formal_cone_cache_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# The cone cache with closed units: a stored proof is reused only for a goal
# that reads the same unit, specialization and instance (two units with one
# output name, a rewiring, two specializations, two instances, a formal block),
# and an unchanged design or a closed unit's body edit still reuses the caller.
sh_test(
    name = "lhd_formal_cone_cache_contracts_test",
    srcs = ["lhd_formal_cone_cache_contracts_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# The cone cache keys a goal by its footprint: the assumes that meet its cone,
# the reset length only for state it decides, no instance path. Each edit's
# incremental run agrees with its cold run, goal by goal.
sh_test(
    name = "lhd_formal_cone_cache_footprint_test",
    srcs = ["lhd_formal_cone_cache_footprint_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# The footprint of each closed unit in formal_report.json: what it reads, the
# registers it writes and what writes each one, what it never writes.
sh_test(
    name = "lhd_formal_unit_footprint_test",
    srcs = ["lhd_formal_unit_footprint_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# Cross-version reuse in the ABC pre-pass: equivalence, counterexample replay,
# PDR invariant (Houdini-filtered).
# Same-cycle env assumes constrain asserts that come earlier in occurrence order.
sh_test(
    name = "lhd_formal_assume_order_test",
    srcs = ["lhd_formal_assume_order_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# Hierarchical reads into child instances see the child's value.
sh_test(
    name = "lhd_formal_hier_ref_test",
    srcs = ["lhd_formal_hier_ref_test.sh"],
    data = [
        "formal_hier_ref.sv",
        "formal_hier_ref_up.sv",
        "//lhd",
    ],
    tags = ["no-sandbox"],
)

# Case equality against an X/Z constant is two-state, not X-as-0.
sh_test(
    name = "lhd_formal_xcheck_test",
    srcs = ["lhd_formal_xcheck_test.sh"],
    data = [
        "formal_xcheck.sv",
        "//lhd",
    ],
    tags = ["no-sandbox"],
)

sh_test(
    name = "lhd_hier_ref_names_smoke",
    srcs = ["lhd_hier_ref_names_smoke.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "sim_hier_array_element_test",
    size = "medium",
    srcs = ["sim_hier_array_element_test.sh"],
    data = ["//lhd"],
    env = {"LHD": "lhd/lhd"},
)

[sh_test(
    name = "lhd_loop_independent_clocks_%s_%s_smoke" % (design, backend),
    srcs = ["lhd_loop_independent_clocks_smoke.sh"],
    args = [design, backend],
    data = ["//lhd"],
) for design in ["twoclk", "twoclk_ungated", "fusedg"] for backend in ["llvm"]]

test_suite(
    name = "lhd_loop_independent_clocks_smoke",
    tests = [
        ":lhd_loop_independent_clocks_%s_%s_smoke" % (design, backend)
        for design in ["twoclk", "twoclk_ungated", "fusedg"]
        for backend in ["llvm"]
    ],
)

sh_test(
    name = "lhd_formal_reuse_test",
    srcs = ["lhd_formal_reuse_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# Reuse soundness corners: Houdini early return, assume that breaks after the failure.
sh_test(
    name = "lhd_formal_reuse_sound_test",
    srcs = ["lhd_formal_reuse_sound_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# ABC bmc3 pre-pass: same verdicts, depths, failing cycles and witnesses as the
# cvc5-only run.
sh_test(
    name = "lhd_formal_abc_bmc_test",
    srcs = ["lhd_formal_abc_bmc_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

sh_test(
    name = "lhd_formal_cache_split_test",
    srcs = ["lhd_formal_cache_split_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

sh_test(
    name = "lec_formal_helpers_test",
    size = "medium",
    srcs = ["lec_formal_helpers_test.sh"],
    data = ["//lhd"],
)

# Tier-2 uncertain state correspondence: semdiff full-match pairs
# injected as uncertain (self-certifying ind PASS, drop-all+retry-once on
# REFUTE, bounded bmc accepted only after pair-free reset/no-reset retry),
# entity-keyed pair hints replayed warm.
sh_test(
    name = "lec_state_pairing_test",
    size = "medium",
    srcs = ["lec_state_pairing_test.sh"],
    data = ["//lhd"],
)

# run_id slice scoping: a lec lg: side hashes only its --top slice, so edits
# to modules outside the proven subtree keep the run_id; edits to a Sub child
# move it; an unresolvable top falls back to whole-directory hashing.
sh_test(
    name = "lhd_runid_slice_test",
    srcs = ["lhd_runid_slice_test.sh"],
    data = ["//lhd"],
)

# run_id hashes the Pyrope import closure (an imported file edit moves it, a
# shared harness over different designs does not alias) and the lec side role.
sh_test(
    name = "lhd_runid_import_test",
    srcs = ["lhd_runid_import_test.sh"],
    data = ["//lhd"],
)

# import("prp/cursor") reaches the library inside lhd from any directory, cold
# and warm, and never as a file of the design; its hardware against hand-written
# Verilog.
sh_test(
    name = "lhd_prp_library_test",
    srcs = ["lhd_prp_library_test.sh"],
    data = ["//lhd"],
)

# unset-unused-field on detupled wire-bundle leaves: a driven+consumed u64
# field must not false-positive (its reads/writes ride plain dotted refs and
# its width defeats the 62-bit bw-range proxy), and a never-touched leaf must
# still be reported (it materializes no bundle entry — the declare-side
# enumeration catches it).
sh_test(
    name = "unset_unused_field_warning_test",
    srcs = ["unset_unused_field_warning_test.sh"],
    data = ["//lhd"],
)

# Regression: a kind-change ("a variable's type cannot change") diagnostic must
# report its source span (file + line), not "span":null. Guards both the
# constprop array/field store path (cursor left invalid by the sibling walk) and
# the typecheck scalar store path (emit helper's empty default span).
sh_test(
    name = "lhd_diag_span_test",
    size = "large",
    srcs = ["lhd_diag_span_test.sh"],
    data = ["//lhd"],
)

# Regression for the cvc5 LEC "phantom headroom bit" false REFUTE: a flop
# declared wider on one side (cgen's signed spare-bit `reg [1:0]` for a u1
# value) must share its power-on state at the MIN corresponding width, extended
# on the wide side — a free headroom bit spuriously refutes an equivalent pair
# (the DelayNWithValid shape). Also guards soundness: a genuinely-2-bit counter
# vs a u1 twin must still REFUTE. Uses the equiv pair as data; cvc5-only.
sh_test(
    name = "lec_flop_init_headroom_test",
    size = "large",
    srcs = ["lec_flop_init_headroom_test.sh"],
    data = [
        "//inou/prp:equiv_tests",
        "//lhd",
    ],
)

# Type-C whole-net false comb loop on the SIM-emission path: a struct net
# whole-'{...}'-assigned with later elements reading earlier FIELDS of the same
# net (acyclic per field, cyclic per whole net) must sim-emit — the slang
# reader keeps it a per-field bundle (whole_copied_selfref_pattern). Guards the
# dominant XiangShan `lhd sim` error family (DretEventModule et al.).
sh_test(
    name = "sim_selfref_struct_test",
    size = "large",
    srcs = ["sim_selfref_struct_test.sh"],
    data = [
        "//inou/prp:equiv_tests",
        "//lhd",
    ],
)

sh_test(
    name = "sim_genblock_wire_arms_test",
    size = "small",
    srcs = ["sim_genblock_wire_arms_test.sh"],
    data = ["//lhd"],
    env = {"LHD": "lhd/lhd"},
)

# The MEMORY half of the same machinery: `ordering="none"` (the Memory cell's
# `undef` matrix) must leave a same-cycle read-during-write window undefined for
# the miter, so BOTH the committed-value and the forwarding implementation of it
# prove -- while a bug OUTSIDE that window still refutes.
sh_test(
    name = "lec_mem_undef_test",
    size = "large",
    srcs = ["lec_mem_undef_test.sh"],
    data = ["//lhd"],
)

# Regressions for the slang reader's `wire` classification (back-edge-only, not
# blanket-wiring a false SCC) and the multi-write `wire` split (mut accumulator +
# single bridge). Emitted Pyrope must recompile AND cvc5-prove equivalent to the
# source (just //lhd).
sh_test(
    name = "slang_wire_classification_test",
    size = "large",
    srcs = ["slang_wire_classification_test.sh"],
    data = ["//lhd"],
)

# Regression for the slang reader's STRUCT-net `wire` classification: a
# module-scope struct net the dataflow sort places after one of its readers must
# be wire-classified like the scalar in the same position. Pre-declaring struct
# leaves before `wire_syms_` existed locked them into `mut`, so the early read
# resolved to nil and the inter-module connection was silently severed (448
# warnings / 85 X-tied ports on lhdsuite //bench:minion). Also pins the
# deliberately-not-promoted RMW case and the wire-classified output port (just
# //lhd).
sh_test(
    name = "slang_struct_net_wire_test",
    size = "medium",
    srcs = ["slang_struct_net_wire_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "slang_struct_flat_bus_split_test",
    size = "medium",
    srcs = ["slang_struct_flat_bus_split_test.sh"],
    data = ["//lhd"],
)

# Regression for SCALAR named-type aliases (`type W = u10; wire x:W`, local or
# imported `pkg.W`) carrying their width to the declaration, plus the `pub type`
# grammar needed to export a scalar alias from a package unit (just //lhd).
sh_test(
    name = "scalar_named_type_test",
    size = "medium",
    srcs = ["scalar_named_type_test.sh"],
    data = ["//lhd"],
)

# Regression for named-constant provenance in slang→Pyrope emission
# (compile.slang.preserve_param_provenance): symbolic `pkg.PARAM` refs + a
# `pub comptime const` package unit with REAL values under constprop=0 and =1,
# a value-preserving-only conversion peel, recompile of the emitted Pyrope, and
# cvc5 LEC vs the source SV (just //lhd).
sh_test(
    name = "slang_param_provenance_test",
    size = "large",
    srcs = ["slang_param_provenance_test.sh"],
    data = ["//lhd"],
)

# Regressions for the slang-reader/tolg features the minion IP needed: multi-dim
# unpacked struct arrays (linearized tuple memory, LEC'd), latch-based ICG state
# + generate-for reg arrays on a derived clock, HierarchicalValue assignment
# targets, widening-cast declared-range aliasing, and structs first written
# inside a unique-case arm (just //lhd).
[
    sh_test(
        name = "slang_minion_features_" + group + "_test",
        size = "medium",
        srcs = ["slang_minion_features_test.sh"],
        args = [group],
        data = ["//lhd"],
        tags = ["cpu:2"],
    )
    for group in ["frontend", "unsigned_widen", "dynamic_write", "output_boundary"]
]

test_suite(
    name = "slang_minion_features_test",
    tests = [":slang_minion_features_" + group + "_test" for group in ["frontend", "unsigned_widen", "dynamic_write", "output_boundary"]],
)

# LIVE blast-radius test: edge
# normalization must stay OFF the synthesis path (lhd compile still emits a real
# always_latch / negedge -- the netlist handed to ABC has to contain the actual
# hardware), and must be SKIPPED rather than run-as-a-no-op on a design with no
# latch, no negedge state and one clock net. Both directions are asserted, so a
# trigger that under-fires OR over-fires fails here.
sh_test(
    name = "single_edge_scope_test",
    size = "large",
    srcs = ["single_edge_scope_test.sh"],
    data = ["//lhd"],
)

# LIVE TRACKER: a latch or negedge flop inside a DEF is
# refused (not lowered), which is exactly why lhdsuite's minion still needs its
# `lec_trust` list -- running minion_lec with an EMPTY list refuses naming
# `prim_rf_1r1w_preview_p2` and friends. This pins that the refusal is HONEST and
# NAMES the def (it used to come back falsely PROVEN), that `formal.lec.trust`
# still works as the escape hatch, and -- the part that keeps it a real test --
# that the refusal stays NARROW: a def with only posedge state, and an
# instantiated clock-gate cell, must both still pass.
sh_test(
    name = "single_edge_hier_latch_test",
    size = "large",
    srcs = ["single_edge_hier_latch_test.sh"],
    data = ["//lhd"],
)

# Clock_cell recognition at the Sub boundary: the
# cases INLINING structurally cannot cover (a TRUSTED gate, a MEMORY clock, and
# an enable that is a CONE rather than a bare port).
sh_test(
    name = "clock_cell_test",
    size = "large",
    srcs = ["clock_cell_test.sh"],
    data = ["//lhd"],
)

# Gate for the FORMAL PHASE SCHEDULE:
# one source period encoded as ordered microsteps, so a latch closes and a
# negedge endpoint commits INSIDE the period the old encoding collapsed. Every
# proof is paired with a REFUTATION that must still fire -- a symmetric
# before/after check cannot see a transformation that is wrong but applied to
# both sides, so each mutant is built to be indistinguishable from the positive
# case unless the schedule is real (swapped latch windows; a clock guard sampled
# before the rise instead of before the fall). Case 3 pins that turning the
# schedule OFF still fails closed, by name.
sh_test(
    name = "phase_schedule_test",
    size = "large",
    srcs = ["phase_schedule_test.sh"],
    data = ["//lhd"],
)

# formal.lec.int_blast (cvc5 solve-bv-as-int): the translation to unbounded
# integers is equisatisfiable, so it must never change a verdict -- PROVEN stays
# PROVEN (comb and sequential), and a REFUTED must keep its CONCRETE
# counterexample (a witness degrading to UNKNOWN means the model round-trip
# through the translation broke). Also pins the int_blast=auto DEFAULT: a
# starved BV solve of a multiply miter must convert via the min_timeout
# int-blast retry, and int_blast=off must NOT retry. cones=false so cvc5, not
# abc, solves.
sh_test(
    name = "lec_int_blast_test",
    size = "medium",
    srcs = ["lec_int_blast_test.sh"],
    data = ["//lhd"],
)

# ONE EDGE PER MEMORY (user ruling 2026-08-01). The Memory cell has a SINGLE
# global `posclk` while yosys keeps a bit per port, and the reader took the
# WRITE vector whole and dropped RD_CLK_POLARITY — so a negedge synchronous read
# imported as posedge, and a clocked ROM (no write ports ⇒ empty write vector)
# imported as negedge. Both were silent. A memory whose ports commit on
# different edges is not a valid memory, so it is a NAMED refusal; the ROM cases
# pin that the surviving edge now comes from every clocked port, not just the
# write side.
# MEMORY READ FORWARDING under cvc5, MUTANT-GATED. A memory (Pyrope) against
# two named flops + muxes (Verilog), with a self-referential write and a
# forwarding read at a RUNTIME index -- the `needs_array` shape. Every proof is
# paired with a mutant that must still refute (forward dropped; forward not
# gated by the write enable; write-data self-read dropped), because a model that
# silently ignored forwarding would make the mutants equivalent too.
# REGRESSION: a COMBINATIONAL memory (type==2, no clock) must be evaluated on
# EVERY microstep. The M10 phase schedule enumerates CLOCKED endpoints only, so a
# comb array had no entry, fell to the Phase::Rise default, and was suppressed on
# the other three microsteps -- serving STALE reads to anything sampling at fall.
# Needs BOTH a negedge endpoint (else single_step() and the gate never fires) and
# a comb ARRAY (a scalar read is not a Memory cell), which is why it hid inside a
# register file. Reduced from minion's prim_rf_1r1w_diff_preview, sub-second.
sh_test(
    name = "mem_partsel_write_test",
    size = "small",
    srcs = ["mem_partsel_write_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

# A disabled SYNCHRONOUS read HOLDS its output register. RD_EN on a sync read
# port is a clock enable, which is what pass.lean models and what
# pass.single_edge relies on when it folds a gated clock into that enable.
#
# Drives the SHIPPED wrapper with a Verilog testbench instead of inferring a
# memory from RTL. That is deliberate: the reader runs `memory -nomap -nordff`,
# so `memory_dff` never folds a read register into a memory and NO RTL path
# produces a sync read port. Driving the model directly tests the contract that
# the generator and the shipped wrappers both implement, without depending on
# an inference path that no longer forms the shape.
sh_test(
    name = "mem_multiread_hold_test",
    size = "small",
    srcs = ["mem_multiread_hold_test.sh"],
    data = ["//tech:cgen_memory_rtl"],
    tags = ["no-sandbox"],  # drives iverilog or verilator
)

sh_test(
    name = "mem_forward_test",
    size = "medium",
    srcs = ["mem_forward_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],  # runs the in-process cvc5 solver on compiled RTL
)

# Memory partial writes lower to write-MASKED ports (wensize lanes): no
# old-value read port, lanes merge in one cycle, an inline reset array
# forwards per lane; a last-lane-only mutant must refute.
sh_test(
    name = "mem_masked_write_test",
    size = "small",
    srcs = ["mem_masked_write_test.sh"],
    data = ["//lhd"],
    tags = ["no-sandbox"],
)

sh_test(
    name = "mem_clock_edge_test",
    size = "medium",
    srcs = ["mem_clock_edge_test.sh"],
    data = ["//lhd"],
)

# REGRESSION: a TRUSTED def's struct ports must pair across the two front ends.
# Box ports are keyed by NAME, so a flat bus on one side and per-leaf ports on
# the other never meet — the box outputs become unrelated free symbols and the
# parent goes Unknown (a false REFUTED at scale; symmetrically it can HIDE a
# real difference). Fixed by making a struct ALWAYS a bundle inside LiveHD
# (both front ends agree); `flat_top_io` packs only the top interface, where
# generated-vs-original Verilog equivalence needs it. This was the root cause
# of lhdsuite //bench:minion_lec's prim_mul_div / tensor_load refutations.
sh_test(
    name = "lec_trusted_box_struct_port_test",
    size = "medium",
    srcs = ["lec_trusted_box_struct_port_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "mem_ordering_test",
    size = "large",
    srcs = ["mem_ordering_test.sh"],
    # _FLOW_DATA (lhd + the yosys lgcheck scripts) + the hermetic Liberty: the
    # abc write-priority case tech-maps and LECs, so it needs all three or it
    # degrades to a "skip" and stops covering anything. The shipped wrappers are
    # read directly (the UNDEF-parameter skew check).
    data = _FLOW_DATA + [
        "//inou/prp:abc_tests",
        "//tech:cgen_memory_rtl",
    ],
)

# LIVE test for CLOCK GATING: an ICG is recognized and
# rewritten into a FLOP ENABLE rather than modelled as a gated clock -- sound
# (the encoder has no clock-identity model, so gated and ungated otherwise look
# identical) and cheaper (no per-step commit term). Checks the rewrite through
# `lhd lec` in both directions; with LHD_EXTERNAL_SIM=1 (see AGENTS.md) also
# against Icarus, with the L1 negative control that pins the enable-latch
# bypass: reading the latch's HELD Q instead of the value it passes through is a
# full cycle late and must fail.
sh_test(
    name = "single_edge_icg_test",
    size = "large",
    srcs = ["single_edge_icg_test.sh"],
    data = ["//lhd"],
)

# A clock gate in front of a LATCH (CORE-ET prim_write_commit_en): accepted as
# window-held at P=2, reading the enable latch's HELD Q (no bypass); the same-
# phase gate keeps the bypass path and rule 4 still refuses a same-edge reader.
# LHD_EXTERNAL_SIM=1 adds a source-vs-normalized differential (iverilog, else
# Verilator) with bypass and P=1 negative controls.
sh_test(
    name = "single_edge_latch_icg_test",
    size = "large",
    srcs = ["single_edge_latch_icg_test.sh"],
    data = ["//lhd"],
)

# A GATED memory write clock with no phase divider (P=1): the gate folds into the
# write enable and the port's clock rebinds to the root, so pass.lean emits a
# certificate (it refuses a gate left on a memory clock). With LHD_EXTERNAL_SIM=1
# an Icarus differential against the source, and against a GATE-LESS source as
# the negative control.
sh_test(
    name = "single_edge_memory_gate_p1_test",
    size = "large",
    srcs = ["single_edge_memory_gate_p1_test.sh"],
    data = [
        "//lhd",
        "//tech:cgen_memory_rtl",
    ],
)

# A register array of structs written field by field becomes one wide memory
# word with merged ports: its never-written write lanes are zeroed after
# memory_share (setundef), and each read-data piece gets its own slice
# (lgyosys_tolg resolve_memory). The Lean export accepts it and lec passes.
sh_test(
    name = "yosys_memory_share_undef_test",
    size = "medium",
    srcs = ["yosys_memory_share_undef_test.sh"],
    data = ["//lhd"],
)

# A gate that reaches state as a Clock_cell (Pyrope `Clock(...)`, a chain of
# them, tolg's activation gate, a gated `__memory` clock with a registered read)
# folds into the enables, and the export accepts the result;
# `--set clock_cell_gates=false` restores the skip. With LHD_EXTERNAL_SIM=1 an
# Icarus differential against the real-gate source, with an ungated control.
sh_test(
    name = "single_edge_clock_cell_test",
    size = "large",
    srcs = ["single_edge_clock_cell_test.sh"],
    data = [
        "//lhd",
        "//tech:cgen_memory_rtl",
    ],
)

# A memory written on the FALLING edge is lowered as a negedge flop is: retyped
# to posedge, its write clock rebound to the reference root and its write gated
# to the fall slot; a negedge memory alone still makes P=2. With
# LHD_EXTERNAL_SIM=1 an Icarus differential against the source, with a P=1
# time-base control and a rising-memory control.
sh_test(
    name = "single_edge_memory_negedge_slot_test",
    size = "large",
    srcs = ["single_edge_memory_negedge_slot_test.sh"],
    data = [
        "//lhd",
        "//tech:cgen_memory_rtl",
    ],
)

# A full case's "no branch matched" hold arm (yosys `proc -ifx`) is a FALSE
# combinational cycle: pass.legalize proves it never active and unrolls it; a
# sparse case's reachable hold is a latch, built by the reader. With LHD_EXTERNAL_SIM=1 an
# Icarus differential against the RTL and a swapped-arm control.
sh_test(
    name = "legalize_false_cycle_test",
    size = "medium",
    srcs = ["legalize_false_cycle_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "legalize_hotmux_slice_test",
    size = "medium",
    srcs = ["legalize_hotmux_slice_test.sh"],
    data = ["//lhd"],
    env = {"LHD": "lhd/lhd"},
)

# A DATA-gated latch whose window still reads a clock through logic the pass
# cannot resolve (a gate inside an instance) is refused, not lowered with the
# clock read as data; the same gate written in the top folds, and a window from
# a stateful instance is accepted.
sh_test(
    name = "single_edge_opaque_gate_test",
    size = "medium",
    srcs = ["single_edge_opaque_gate_test.sh"],
    data = ["//lhd"],
)

# CORE-ET's latch primitives read as the CORE-ET rows are (yosys-slang,
# setundef=zero): the `Ror(clk)` phase spelling and the known-constant hold arm
# normalize without the clock read as data, the preview latch on a gated clock is
# admitted only for a falling-edge reader, and with LHD_EXTERNAL_SIM=1 an Icarus
# differential against the RTL (P=1 and gate-less negative controls).
sh_test(
    name = "single_edge_setundef_latch_test",
    size = "large",
    srcs = ["single_edge_setundef_latch_test.sh"],
    data = ["//lhd"],
)

# A DATA-gated latch (PicoRV32's `always @*` case with an unassigned arm) read
# in the same cycle -- by a posedge flop, an output and logic -- is lowered
# transparent; with LHD_EXTERNAL_SIM=1 an Icarus differential against the RTL,
# with the old flop-with-enable lowering as the negative control.
sh_test(
    name = "single_edge_data_latch_test",
    size = "large",
    srcs = ["single_edge_data_latch_test.sh"],
    data = ["//lhd"],
)

# LIVE test: all FOUR commit classes
# (posedge, negedge, transparent-high, transparent-low) in ONE module.
# Discrimination is checked through `lhd lec` (collapsing any two classes must
# REFUTE, and a semantically-identical rewrite must still PROVE). With
# LHD_EXTERNAL_SIM=1 the transformation ITSELF is also validated trace-level
# against Icarus (source always_latch + negedge vs the normalized posedge flops +
# phase divider, with P=1 and slot-swap negative controls) -- the independent
# oracle the cross-model gating rule asks for, since our own encoder on both
# sides of a miter cannot see a transformation that is wrong but applied
# identically to both.
sh_test(
    name = "single_edge_four_classes_test",
    size = "large",
    srcs = ["single_edge_four_classes_test.sh"],
    data = ["//lhd"],
)

# LIVE test — the latch's cell
# identity and the consumers that had to learn about it. Its headline is a
# NEGATIVE case: implementing Pyrope-authored active-low enable as a bare
# polarity-pin flip is a SILENT MISCOMPILE (tolg bakes `din = cond ? d : q` from
# the same condition, so a flipped enable makes the latch write ITSELF and never
# capture din), and a symmetric before/after gate cannot see it — it was caught
# only by LEC-ing against an independent golden. The attribute is therefore
# REFUSED, and the test pins both the refusal and the correctness of the
# spelling it recommends (`if !g`), including a vacuity guard that the oracle
# really does REFUTE the opposite polarity. Also covers pass/abc treating a
# Latch as a boundary (it used to reject the whole region) and a
# color+partition+compile flow emitting elaborable Verilog.
sh_test(
    name = "latch_clock_identity_test",
    size = "large",
    srcs = ["latch_clock_identity_test.sh"],
    data = [
        "//inou/prp:abc_tests",  # the toy liberty library
        "//inou/yosys:scripts",  # lgcheck: the polarity-discriminating oracle
        "//lhd",
    ],
)

# LIVE test — latch Verilog
# emission + round-trip. Both bugs M1 fixed were invisible to a yosys-only gate,
# which is why the six live prp-equiv-latch_* pairs kept PROVING while the
# emitter was broken: (1) `process_latch` read din/enable through
# get_wire_or_const, so a fanout-1 enable came out as a bare UNDECLARED
# identifier — directly reproducible through the yosys importer; cprop now
# removes tolg's redundant Pyrope hold mux, so the Pyrope half below also pins
# the resulting fanout-1 enable and canonical RAW D + EN form; (2) emission was
# `always @*` + blocking `=`, which our own slang reader reads back as plain
# comb, so Verilog -> slang silently LOST the Latch cell. Both halves were
# verified to fail on the pre-M1 emitter before landing.
sh_test(
    name = "latch_verilog_emission_test",
    size = "large",
    srcs = ["latch_verilog_emission_test.sh"],
    data = [
        "//inou/yosys:scripts",  # lgcheck, for the round-trip LEC leg
        "//lhd",
    ],
)

# A register an async-reset block writes only outside its reset branch (yosys
# $dffe, EN = reset, EN_POLARITY 0) must hold while reset is high. The importer
# inverted a SIGNED pick of EN, so the enable stayed on during reset. Icarus
# compares source and emitted netlist through a reset window, for both Verilog
# readers (LHD_EXTERNAL_SIM=1); verified to fail before the fix.
sh_test(
    name = "yosys_inverted_enable_reset_test",
    size = "small",
    srcs = ["yosys_inverted_enable_reset_test.sh"],
    data = ["//lhd"],
)

# `lhd lec` soundness around gated latches and the edge-normalization time
# base: a latch transparent while its gated clock is off (or opened by an OR-ed
# reset) is refused instead of refuted/proved as a hold, an ICG enable latch
# open on the gated phase is never bypassed, and a negedge register against a
# netlist of DFF cell instances reaches a verdict instead of stopping at "edge
# normalization failed". Each "must not" pair reproduced before the fix; the
# controls pin that the engines still decide the legitimate shapes.
sh_test(
    name = "lec_gated_latch_soundness_test",
    size = "large",
    srcs = ["lec_gated_latch_soundness_test.sh"],
    data = [
        "abc_icg_mix.v",
        "abc_icg_qn.lib",
        "//lhd",
    ],
)

# LIVE fail-closed test. Every
# shape it covers used to report SUCCESS while silently doing the wrong thing,
# which makes every downstream gate vacuous: a latch design under `lhd formal
# verify` exited 0 on an ENCODER REFUSAL (distinct from a solver give-up — no
# budget can help, so it must fail immediately); `lhd sim`
# on a latch died with a misleading `combinational-loop` error naming an
# internal node; and a gated-clock or two-clock design simulated to a
# plausible-looking WRONG waveform at exit 0. Asserts the diagnostic CODE, not
# just the nonzero exit (a crash also exits nonzero), and pins the negative side
# too: an ordinary single-clock design must still simulate.
sh_test(
    name = "latch_fail_closed_test",
    size = "large",
    srcs = ["latch_fail_closed_test.sh"],
    data = ["//lhd"],
)

# LIVE test — the latch CONTRACT
# CHECK. The flop-with-enable/commit-class latch model is an abstraction with a
# PRECONDITION (no time borrowing), so the precondition is checked, never
# assumed: graph/latch_contract.cpp fails closed with a distinct diagnostic on
# each of the three violation shapes (self-timed gate, Q->own-D comb path, comb
# path between simultaneously-transparent latches).
#
# The ACCEPTANCE half is what makes it a real test — a checker that rejects
# everything passes all three rejections. It pins that a master/slave pair
# (opposite phases of one gate, with a comb path between them) is ACCEPTED, that
# every shipped latch fixture still compiles, and — the sharpest discriminator —
# that a same-phase twin of that master/slave design differing by exactly ONE
# `!` flips the verdict. Both-accept or both-reject means rule C has gone blind.
sh_test(
    name = "latch_contract_check_test",
    size = "large",
    srcs = ["latch_contract_check_test.sh"],
    data = [
        "//inou/prp:equiv_tests",  # the shipped latch fixtures must keep compiling
        "//lhd",
    ],
)

# LEC and formal range over the values an input's integer type declares
# (`Unsigned(max=4)`), refute inside them only, and name the ports.
sh_test(
    name = "lec_declared_range_test",
    srcs = ["lec_declared_range_test.sh"],
    data = ["//lhd"],
)

# Regression for the lec leaf<->flat-bus port correspondence: a design whose
# tuple-typed ports compile to per-leaf dotted io (`req.a`, `req.b`) must
# PROVE against the same design compiled with ONE flat packed bus port
# (first-declared leaf = MSB, SV packed layout), REFUTE on real diffs, and
# stay Unknown (not crash/prove) on width-sum mismatches (just //lhd).
sh_test(
    name = "lec_tuple_port_flat_test",
    size = "large",
    srcs = ["lec_tuple_port_flat_test.sh"],
    data = ["//lhd"],
)

# Regression for tuple-typed-port CALL SITES: named tuple actuals on mod and
# comb Sub calls (runner re-emits the leaf expansion as dotted named actuals),
# dot-form multi-output instance reads (`r.rsp.sum`), and escaped dotted
# instance-connection names in emitted Verilog (just //lhd).
sh_test(
    name = "tuple_port_callsite_test",
    size = "large",
    srcs = ["tuple_port_callsite_test.sh"],
    data = ["//lhd"],
)

# Hierarchical-LEC box-instance correspondence + verdict safety: stateless
# collapsed leaves prove reversed interchangeable instances PAIRING-FREE
# (per-def UF congruence), stateful ones pair name-first (sorted cross-design
# UF input layout), an occurrence-mispaired anonymous pair is rescued by the
# driver's flat confirmation, and a REAL bug in the same shapes still exits
# REFUTED (the fallback never launders a genuine fail).
sh_test(
    name = "lec_box_pairing_test",
    size = "large",
    srcs = ["lec_box_pairing_test.sh"],
    data = ["//lhd"],
)

# Call-site `name=` (`f::[name=inst](args)`) sets the Sub instance name and
# `reg x:[name="..."]` sets the local flop name, so a `mod` instantiated twice
# yields the hierarchical flop names (pipeA_ex_mem.reg_mem_writedata, …) LEC
# uses to correspond state with a hierarchical Verilog reference (cvc5-proven).

# compile.upass.inline=false leaves a fully-defined `comb` as a Sub module
# INSTANCE (tolg lowers it) instead of inlining it into the caller — preserving
# the comb boundary for debug/optimization. Asserts the flatten-vs-instance
# structural split, that the two builds are LEC-equivalent, and that
# overload/closure dispatch (no Sub form) and the comb-can't-instantiate-mod
# rule are unaffected.
sh_test(
    name = "inline_disable_test",
    size = "large",
    srcs = ["inline_disable_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "pyrope_migration_test",
    size = "small",
    srcs = ["pyrope_migration_test.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "inline_loop_record_test",
    size = "small",
    srcs = ["inline_loop_record_test.sh"],
    data = ["//lhd"],
)

# compile.specialize_modules keeps a --top that another unit instantiates.
sh_test(
    name = "specialize_modules_top_test",
    size = "small",
    srcs = ["specialize_modules_top_test.sh"],
    data = ["//lhd"],
)

# Hierarchical input (prerequisite for ABC mapping): color + partition
# descend a multi-module Pyrope hierarchy (combinational + sequential fixtures),
# re-link Sub instances, and the partitioned design stays LEC-equivalent.
sh_test(
    name = "lhd_partition_hier_test",
    size = "large",
    srcs = ["lhd_partition_hier_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:hier_tests"],
)

# `pass.color synth` colours the FLAT view of the hierarchy (virtual
# flattening), so a colour can span module boundaries. It rewrites nothing --
# the flat def is scratch -- and instead records "hier_flat":true, which is what
# makes pass.partition / pass.abc flatten downstream. Only an end-to-end run can
# see that handoff, and that the flattened result is still LEC-equivalent.
sh_test(
    name = "lhd_color_hier_flat_test",
    size = "large",
    srcs = ["lhd_color_hier_flat_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:hier_tests"],
)

# `lhd pass abc` technology-maps a colored combinational design to a
# standard-cell netlist (blackbox Sub cells), `pass liberty gensim` models each
# cell, and the netlist is LEC-equivalent to the original logic (+ a negative
# control). Hermetic via a small vendored Liberty.
sh_test(
    name = "lhd_abc_test",
    size = "large",
    srcs = ["lhd_abc_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

sh_test(
    name = "lhd_satopt_test",
    size = "large",
    srcs = ["lhd_satopt_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

# A dynamic word select maps as an affine word mux with satopt on and off,
# on is not larger, and both netlists LEC against their compiled reference.
sh_test(
    name = "lhd_satopt_word_select_test",
    size = "large",
    srcs = ["lhd_satopt_word_select_test.sh"],
    data = _FLOW_DATA + [
        "satopt_word_select.sv",
        "//inou/prp:abc_tests",
    ],
)

# A Bedrock-style 5x34 one-hot mux under the hermetic NLDM Liberty. The default
# fanout treatment must not invoke an unconstrained speed-grade upsize after the
# requested delay is already met.
sh_test(
    name = "lhd_abc_onehot_qor_smoke",
    size = "large",
    srcs = ["lhd_abc_onehot_qor_smoke.sh"],
    data = _FLOW_DATA + [
        "br_mux_onehot.sv",
        "//inou/prp:abc_tests",
    ],
)

# incremental pass.abc. A persistent region cache keyed by a
# canonical digest: a NoChange run is all hits and zero ABC; editing one module
# re-synthesizes only the regions it touched; every assembled netlist is
# LEC-gated against the original logic.
[sh_test(
    name = "lhd_abc_incr_test" + suffix,
    size = "large",
    srcs = ["lhd_abc_incr_test.sh"],
    data = _FLOW_DATA + [
        "//inou/prp:abc_tests",
        "//inou/prp:hier_tests",
    ],
    env = {"MAPPER": mapper},
) for suffix, mapper in _MAPPERS]

# `lhd synth`: the one-shot compile -> color synth -> abc -> opentimer flow
# over one in-memory design, plus the ONE shared incremental switch
# (lhd.incremental): workdir layout, the {kind:synth, abc, sta} qor member,
# warm re-run hits at both tiers with byte-identical Verilog, an honest cold
# run, no-workdir scratch mode with --emit-dir lg:/report:, a read-only lg:
# input, and the negative controls (one Liberty spelling, retired cache flags).
[sh_test(
    name = "lhd_synth_test" + suffix,
    size = "large",
    srcs = ["lhd_synth_test.sh"],
    data = _FLOW_DATA + [
        "//inou/prp:abc_tests",
        "//inou/prp:hier_tests",
    ],
    env = {"MAPPER": mapper},
) for suffix, mapper in _MAPPERS]

# `lhd synth` incremental API: the synth dir's manifest.json records the command,
# a bare `lhd synth` inside it replays, skips when done, re-shows the stats.
sh_test(
    name = "lhd_synth_replay_test",
    size = "large",
    srcs = ["lhd_synth_replay_test.sh"],
    data = _FLOW_DATA + [
        "//inou/prp:abc_tests",
        "//inou/prp:hier_tests",
    ],
)

# pass.abc memory admission. A whole-design ABC region can
# exhaust the machine (flat XSCore reached 221 GB before the OS killed it), so
# pass.abc samples its own RSS while bit-blasting and refuses a region that will
# not fit. Pinned with lhd.ram_max_gb below lhd's own footprint so the refusal
# is deterministic on any host: TIMEOUT-memory refusal + emit no partial netlist + the removed
# allow_oversize is a usage error + no false positive on a design that fits.
[sh_test(
    name = "lhd_abc_memory_test" + suffix,
    size = "large",
    srcs = ["lhd_abc_memory_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
    env = {"MAPPER": mapper},
) for suffix, mapper in _MAPPERS]

# No up-front design-size gate (ruling 2026-10-14): pass.color still warns about
# a flattened design over LHD_LARGE_DESIGN_NODES (pinned tiny here), but
# pass.abc and lec ATTEMPT it, and the removed pass.abc/formal allow_oversize
# options are usage errors rather than silently accepted.
sh_test(
    name = "lhd_size_gate_test",
    size = "large",
    srcs = ["lhd_size_gate_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

# `lhd pass opentimer` STA on pass.abc-mapped modules — comb
# region + flat sequential (flop-boundary), timing.json + envelope qor member,
# and the non-Liberty-Sub / bogus-top negative controls.
sh_test(
    name = "lhd_opentimer_test",
    size = "large",
    srcs = ["lhd_opentimer_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

sh_test(
    name = "lhd_sta_critical_smoke",
    srcs = ["lhd_sta_critical_smoke.py"],
    data = [
        "//inou/prp:abc_tests",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_effort_smoke",
    size = "small",
    srcs = ["lhd_effort_smoke.py"],
    data = ["//lhd"],
)

# INCREMENTAL pass.opentimer: the whole-design STA result cache under --workdir,
# keyed on the netlist's canonical digest + the timing environment. An unchanged
# netlist replays a byte-identical timing.json without parsing the Liberty; a
# re-mapped netlist, a changed option and a salt mismatch all re-time; and a warm
# `lhd synth --stats` re-stamps only `resynth`.
sh_test(
    name = "lhd_sta_incr_test",
    size = "large",
    srcs = ["lhd_sta_incr_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

# `{ ::[abc='…', color=N] … }` block-scoped synthesis attributes —
# LEC-invariant annotation, own region + per-region flow override (with and
# without a pass.color run: seeded precedence), netlist LEC vs the partition
# twin, and the unknown-attr / interpolation-trap negative controls.
sh_test(
    name = "lhd_block_attr_test",
    size = "large",
    srcs = ["lhd_block_attr_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

# Partition-boundary environment (pass/abc/abc_boundary.cpp): a region is sized
# against the loads, drivers and timing budgets beyond its ports (NAND2x1 ->
# NAND2x2 on the crossing driver), the refined netlist LECs against the
# partition twin, boundary=false restores the load-free ports, and an all-hit
# incremental run reuses the refined bodies without starting ABC.
sh_test(
    name = "lhd_abc_boundary_test",
    size = "large",
    srcs = ["lhd_abc_boundary_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

# pass/sweep (compile.flatten / compile.unknown_zero / compile.sweep): flop counts of
# the mapped fixture with each option alone and together, a live stub that must keep
# everything, an x-driven stub that folds only under unknown_zero, and the flattened +
# swept compile result proven (bounded, from reset) equivalent to the default one.
sh_test(
    name = "lhd_sweep_test",
    size = "large",
    srcs = ["lhd_sweep_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_q.lib",
        "sweep_mini.sv",
    ],
)

# A rolled loop compiled to ln: and lowered from the ln: unit: the carry seed must survive.
sh_test(
    name = "lhd_rolled_ln_roundtrip_test",
    srcs = ["lhd_rolled_ln_roundtrip_test.sh"],
    data = _FLOW_DATA + ["rolled_ln_roundtrip.prp"],
)

# A lowered memory with narrow read windows or write lanes maps to fewer cells when the module
# boundary does not hide what the parent knows, and the mapped netlists are LEC-equivalent to the source.
test_suite(
    name = "lhd_abc_zero_bits_test",
    tests = [":lhd_abc_zero_bits_" + claim for claim in ["mem", "lanes", "shared"]],
)

[sh_test(
    name = "lhd_abc_zero_bits_" + claim,
    size = "small",
    timeout = "short",
    srcs = ["lhd_abc_zero_bits_test.sh"],
    data = _FLOW_DATA + [
        "abc_zero_bits.sv",
        "//inou/prp:abc_tests",
    ],
    env = {"ZERO_BITS_CASE": claim},
) for claim in ["mem", "lanes", "shared"]]

# Every selectable adder architecture (rca/cska/cla + block_size)
# tech-maps the arithmetic fixture and is LEC-equivalent to the original logic
# (MAPPER=abc; the _bsyn twin proves the native mapper's outputs LEC-equivalent).
[sh_test(
    name = "lhd_abc_arith_test" + suffix,
    size = "large",
    srcs = ["lhd_abc_arith_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
    env = {"MAPPER": mapper},
) for suffix, mapper in _MAPPERS]

# The multiplier (array), right-shift (sra) and division
# bit-blast. Maps mult/sra/div (no div-blackbox diagnostic), proving the mapped
# hierarchy LEC-equivalent to the original logic over signed and unsigned
# operands, plus a non-default adder (MAPPER=abc) and a no-lib negative control.
[sh_test(
    name = "lhd_abc_math_test" + suffix,
    size = "large",
    srcs = ["lhd_abc_math_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
    env = {"MAPPER": mapper},
) for suffix, mapper in _MAPPERS]

# Asynchronous-reset registers map onto the Liberty's clear/preset flop cells
# (single-output cells and a dual inverted-output cell), proven by
# the graph-native LEC and by lgyosys on the Verilog netlist + gensim models;
# a flipped reset value and an async-made-sync reset must refute.
[sh_test(
    name = "lhd_abc_arst_test" + suffix,
    srcs = ["lhd_abc_arst_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_mix.v",
        "abc_arst_q.lib",
        "abc_arst_qn.lib",
    ],
    env = {"MAPPER": mapper},
) for suffix, mapper in _MAPPERS]


# Latch-based clock gates map onto the Liberty's integrated clock-gate cell and
# their registers onto DFF / clear / preset cells clocked by it (two hermetic libraries): graph LEC proves, lgcheck does not refute,
# broken twins refute, and the OR flavour / an ICG-less library keep native
# gates. The OR flavour checks mapped registers and the explicit native fallback.
_ICG_CASES = [
    ("q", "q", "both"),
    ("qn", "qn", "both"),
    ("none", "none", "both"),
    ("n", "n", "both"),
    ("n_mapped", "n_mapped", "both"),
    ("q_negative", "q_negative", "both"),
    ("qn_negative", "qn_negative", "both"),
]

[sh_test(
    name = "lhd_abc_icg_test" + suffix + "_" + tag,
    size = "small",
    srcs = ["lhd_abc_icg_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_q.lib",
        "abc_icg_mix.v",
        "abc_icg_q.lib",
        "abc_icg_qn.lib",
    ],
    env = {
        "MAPPER": mapper,
        "ICG_CASE": case,
        "ICG_CHECK": check,
    },
) for suffix, mapper in _MAPPERS for tag, case, check in _ICG_CASES]

[test_suite(
    name = "lhd_abc_icg_test" + suffix,
    tests = [":lhd_abc_icg_test" + suffix + "_" + tag for tag, _case, _check in _ICG_CASES],
) for suffix, _mapper in _MAPPERS]

# synth.clock.gate: shared register enables become clock gates and user gate cascades collapse; the mapped netlist is PROVEN.
sh_test(
    name = "lhd_clock_gate_test",
    size = "medium",
    srcs = ["lhd_clock_gate_test.sh"],
    data = _FLOW_DATA + [
        "abc_icg_q.lib",
        "clock_gate_chain.prp",
        "clock_gate_share.v",
        "clock_gate_tokens.prp",
    ],
)

sh_test(
    name = "clock_gate_lanes",
    size = "small",
    srcs = ["clock_gate_lanes.py"],
    data = [
        "clock_gate_lanes.prp",
        "clock_gate_lanes.sv",
        "clock_gate_paths.sv",
        "//inou/yosys:inou_yosys_scripts",
        "//lhd",
        "//tech/lhdfake2n:sized",
    ],
)

sh_test(
    name = "memory_word_enable",
    size = "small",
    srcs = ["memory_word_enable.py"],
    data = [
        "//tech/lhdfake2n:base",
        "//lhd",
    ],
)

sh_test(
    name = "memory_reset_storage",
    size = "small",
    srcs = ["memory_reset_storage.py"],
    data = [
        "//tech/lhdfake2n:base",
        "//lhd",
    ],
)

sh_test(
    name = "scratch_workdir",
    size = "small",
    srcs = ["scratch_workdir.py"],
    data = ["//lhd"],
)

sh_test(
    name = "clock_sampled",
    size = "small",
    srcs = ["clock_sampled.py"],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "clock_gate_competition",
    size = "small",
    srcs = ["clock_gate_competition.py"],
    data = [
        "clock_gate_priority.v",
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

[sh_test(
    name = "chain_depth_" + str(length),
    size = "small",
    srcs = ["chain_depth.py"],
    args = [str(length)],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
) for length in [50, 75, 100]]

sh_test(
    name = "clock_gate_depth",
    size = "small",
    srcs = ["clock_gate_depth.py"],
    data = [
        "clock_gate_depth.v",
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "clock_gate_priority",
    size = "small",
    srcs = ["clock_gate_priority.py"],
    data = [
        "clock_gate_priority.v",
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

[sh_test(
    name = "clock_priority_fallback" + suffix,
    size = "small",
    srcs = ["clock_priority_fallback.py"],
    args = args,
    data = [
        "clock_gate_priority.v",
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
) for suffix, args in [("", []), ("_policy", ["policy"])]]

sh_test(
    name = "optional_clock_bypass",
    size = "small",
    srcs = ["optional_clock_bypass.py"],
    data = [
        "optional_clock_bypass.prp",
        "optional_clock_signed.prp",
        "//lhd",
    ],
)

sh_test(
    name = "clock_suggest",
    size = "small",
    srcs = ["clock_suggest.py"],
    data = [
        "//:scripts/clock_suggest.py",
        "//lhd",
    ],
)

sh_test(
    name = "clock_suggest_choices",
    size = "small",
    srcs = ["clock_suggest_choices.py"],
    data = [
        "//:scripts/clock_suggest.py",
        "//lhd",
    ],
)

[sh_test(
    name = "clock_suggest_hierarchy" + suffix,
    args = [group],
    size = "small",
    srcs = ["clock_suggest_hierarchy.py"],
    data = [
        "//:scripts/clock_suggest.py",
        "//lhd",
    ],
) for suffix, group in [("", "binding"), ("_readers", "readers")]]

sh_test(
    name = "clock_suggest_shared",
    size = "small",
    srcs = ["clock_suggest_shared.py"],
    data = [
        "//:scripts/clock_suggest.py",
        "//lhd",
    ],
)

sh_test(
    name = "optional_clock_proof",
    size = "small",
    srcs = ["optional_clock_proof.py"],
    data = [
        "optional_clock_bypass.prp",
        "optional_clock_history.prp",
        "optional_clock_signed.prp",
        "//lhd",
    ],
)

sh_test(
    name = "clock_gated_leaves",
    size = "small",
    srcs = ["clock_gated_leaves.py"],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//inou/prp:equiv_tests",
        "//lhd",
    ],
)

sh_test(
    name = "clock_tied_pins",
    size = "small",
    srcs = ["clock_tied_pins.py"],
    data = [
        "//lhd",
        "//tech/lhdfake2n:base",
    ],
)

sh_test(
    name = "clock_late_bypass",
    size = "small",
    srcs = ["clock_late_bypass.py"],
    data = [
        "//lhd",
        "//tech/lhdfake2n:base",
    ],
)

sh_test(
    name = "clock_data_input",
    size = "small",
    srcs = ["clock_data_input.py"],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

[sh_test(
    name = "clock_bus_input" + suffix,
    size = "small",
    srcs = ["clock_bus_input.py"],
    args = args,
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
) for suffix, args in [("", []), ("_preview", ["preview"])]]

[sh_test(
    name = "clock_fallback" + suffix,
    size = "small",
    srcs = ["clock_fallback.py"],
    args = args,
    data = [
        "clock_fixture.py",
        "//lhd",
        "//tech/lhdfake2n:sized",
    ],
) for suffix, args in [("", []), ("_controls", ["controls"]), ("_optional", ["optional"])]]

# The fixtures below name the winner of a close race between routed clock
# implementations (a hold reserve met by a few ps, a setup gain of one cell).
# The placer reaches them with single-precision sums, and clang rounds those
# differently by optimization level: -O0 fuses a*b+c in the body of a
# dot-product loop, -O2 vectorizes the same loop with a separate multiply.
# The placement then differs by a database unit and another arm wins, so the
# named winners hold for the -c opt build they were measured on.
config_setting(
    name = "opt_numerics",
    values = {"compilation_mode": "opt"},
)

_OPT_NUMERICS = select({
    ":opt_numerics": [],
    "//conditions:default": ["@platforms//:incompatible"],
})

[sh_test(
    name = "clock_capture" + suffix,
    size = "small",
    srcs = ["clock_capture.py"],
    args = args,
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
    target_compatible_with = _OPT_NUMERICS,
) for suffix, args in [("", []), ("_preview", ["preview"]), ("_controls", ["controls"])]]

[sh_test(
    name = "clock_hold_floor" + suffix,
    args = [group],
    size = "small",
    srcs = ["clock_hold_floor.py"],
    data = [
        "clock_fixture.py",
        "//lhd",
        "//tech/lhdfake2n:sized",
    ],
) for suffix, group in [("", "auto"), ("_fixed", "2.25")]]

[sh_test(
    name = "clock_corners" + suffix,
    size = "small",
    srcs = ["clock_corners.py"],
    args = [group],
    data = [
        "clock_fixture.py",
        "//lhd",
        "//tech/lhdfake2n:sized",
    ],
) for suffix, group in [("", "timing"), ("_models", "models"), ("_data", "data"), ("_cache", "cache")]]

sh_test(
    name = "clock_merged",
    size = "small",
    srcs = ["clock_merged.py"],
    data = [
        "clock_fixture.py",
        "//lhd",
        "//tech/lhdfake2n:sized",
    ],
)

sh_test(
    name = "clock_merged_hold",
    args = ["--late-reset"],
    size = "small",
    srcs = ["clock_merged.py"],
    data = [
        "clock_fixture.py",
        "//lhd",
        "//tech/lhdfake2n:sized",
    ],
)

sh_test(
    name = "clock_merged_early",
    args = ["--early"],
    size = "small",
    srcs = ["clock_merged.py"],
    data = [
        "clock_fixture.py",
        "//lhd",
        "//tech/lhdfake2n:sized",
    ],
)

cc_binary(
    name = "clock_unnamed_graph",
    testonly = True,
    srcs = ["clock_unnamed_graph.cpp"],
    copts = COPTS,
    deps = [
        "//graph",
        "@hhds//hhds:graph",
    ],
)

sh_test(
    name = "clock_unnamed",
    size = "small",
    srcs = ["clock_unnamed.py"],
    data = [
        ":clock_unnamed_graph",
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "clock_parent_bits",
    size = "small",
    srcs = ["clock_parent_bits.py"],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

[sh_test(
    name = "clock_gate_copies" + suffix,
    args = [group],
    size = "small",
    srcs = ["clock_gate_copies.py"],
    data = [
        "clock_fixture.py",
        "//lhd",
        "//tech/lhdfake2n:sized",
    ],
) for suffix, group in [("", "replay"), ("_branches", "branches")]]

sh_test(
    name = "clock_gate_sizes",
    size = "small",
    srcs = ["clock_gate_sizes.py"],
    data = [
        "clock_fixture.py",
        "//lhd",
        "//tech/lhdfake2n:sized",
    ],
)

sh_test(
    name = "clock_fixed_flops",
    size = "small",
    srcs = ["clock_fixed_flops.py"],
    args = ["placement"],
    data = [
        "clock_fixture.py",
        "//lhd",
        "//tech/lhdfake2n:sized",
    ],
)

sh_test(
    name = "clock_fixed_outputs",
    size = "small",
    srcs = ["clock_fixed_flops.py"],
    args = ["renamed"],
    data = [
        "clock_fixture.py",
        "//lhd",
        "//tech/lhdfake2n:sized",
    ],
)

sh_test(
    name = "clock_fixed_arrival",
    size = "small",
    srcs = ["clock_fixed_flops.py"],
    args = ["arrival"],
    data = [
        "clock_fixed_arrival.def",
        "clock_fixture.py",
        "//lhd",
        "//tech/lhdfake2n:sized",
    ],
)

[sh_test(
    name = "clock_banks" + suffix,
    args = [group],
    size = "small",
    srcs = ["clock_banks.py"],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
    target_compatible_with = _OPT_NUMERICS,
) for suffix, group in [("", "local"), ("_alternatives", "alternatives")]]

[sh_test(
    name = "clock_split_" + case,
    size = "small",
    srcs = ["clock_split_words.py"],
    args = [case],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
    target_compatible_with = _OPT_NUMERICS if case == "words" else [],
) for case in ["words", "preview", "banks", "bits", "slang", "verilog"]]

[sh_test(
    name = "clock_preview" + suffix,
    args = [group],
    size = "small",
    srcs = ["clock_preview.py"],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
) for suffix, group in [("", "selection"), ("_rcx", "rcx"), ("_alternatives", "alternatives")]]

[sh_test(
    name = "clock_feedback" + suffix,
    args = [group],
    size = "small",
    srcs = ["clock_feedback.py"],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
    target_compatible_with = _OPT_NUMERICS,
) for suffix, group in [("", "replay"), ("_pilot", "pilot")]]

sh_test(
    name = "optional_clock_storage",
    size = "small",
    srcs = ["optional_clock_storage.py"],
    data = ["//lhd"],
)

sh_test(
    name = "optional_clock_gate",
    size = "small",
    srcs = ["optional_clock_gate.py"],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//inou/prp:equiv_tests",
        "//lhd",
    ],
)

# synth.clock.derived: registers on a clock computed inside their region map to
# DFF cells driven by the mapped clock logic; the default keeps them native.
sh_test(
    name = "lhd_abc_derived_clock_test",
    size = "small",
    srcs = ["lhd_abc_derived_clock_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_q.lib",
        "abc_derived_clock.v",
    ],
)

# synth.state_sweep + split_by_demand: an instance whose outputs nobody reads gets its own copy
# of the shared definition, so the state only it carries is swept; proven by the graph-native LEC.
sh_test(
    name = "lhd_synth_demand_split_test",
    size = "small",
    srcs = ["lhd_synth_demand_split_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_q.lib",
        "synth_demand_split.v",
    ],
)

# synth.liberty as a comma-separated list (one merged library per inferred corner) and `lhd @FILE` options.
sh_test(
    name = "lhd_liberty_list_test",
    size = "small",
    srcs = ["lhd_liberty_list_test.sh"],
    data = _FLOW_DATA + [
        "liberty_list.v",
        "liberty_list_comb_ff.lib",
        "liberty_list_comb_ss.lib",
        "liberty_list_macro.lib",
        "liberty_list_seq_ff.lib",
        "liberty_list_seq_ss.lib",
    ],
)

# lhd --bench: the trace of a run's phases (time, memory, busy threads) and its table.
sh_test(
    name = "lhd_bench_test",
    size = "small",
    srcs = ["lhd_bench_test.sh"],
    data = _FLOW_DATA + [
        "liberty_list.v",
        "liberty_list_comb_ss.lib",
        "liberty_list_seq_ss.lib",
    ],
)

# synth.state_sweep's whole-design state proof (pass/synth flat_state): a ring of instances whose registers are
# constant only jointly gets a folded content-named copy without flattening; proven by the graph-native LEC.
sh_test(
    name = "lhd_synth_flat_state_test",
    size = "small",
    srcs = ["lhd_synth_flat_state_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_q.lib",
        "synth_flat_state.v",
    ],
)

# Synthesis determinism: two runs of a flat-state + memory-lowering design, fresh workdirs and temporary
# directories, emit byte-identical netlists and source maps.
sh_test(
    name = "lhd_synth_deterministic_test",
    size = "small",
    srcs = ["lhd_synth_deterministic_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_q.lib",
        "synth_flat_state.v",
        "synth_rom_srcmap.v",
    ],
)

# Signed registers narrowed by the state sweep: a signed tap chain whose low bits nothing observes keeps only the
# observed bits, proven equivalent to the source by the graph-native LEC.
sh_test(
    name = "lhd_synth_signed_dead_test",
    size = "small",
    srcs = ["lhd_synth_signed_dead_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_q.lib",
        "synth_signed_dead.v",
    ],
)

# synth.fanout.replicate (Q-critical register copies, LEC-paired) and the crossing-net share of synth.fanout.max.
sh_test(
    name = "lhd_synth_fanout_split_test",
    size = "small",
    srcs = ["lhd_synth_fanout_split_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_q.lib",
        "synth_fanout_replicate.v",
        "synth_fanout_share.v",
    ],
)

# A gzipped Liberty through the whole synth flow (mapper and timing steps alike), with the same QoR as the plain file.
sh_test(
    name = "lhd_synth_liberty_gz_test",
    size = "small",
    srcs = ["lhd_synth_liberty_gz_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_q.lib",
        "synth_signed_dead.v",
    ],
)

# A signoff library (CCS, LVF, noise tables) through its slim copy: the same QoR, diagnostics and timing as its NLDM twin.
sh_test(
    name = "lhd_synth_liberty_slim_test",
    size = "small",
    srcs = ["lhd_synth_liberty_slim_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_q.lib",
        "synth_signed_dead.v",
    ],
)

# Constant bits across instance boundaries (synth.state_sweep): fewer gates than with it off, proven equivalent to the source
# by the graph-native LEC.
sh_test(
    name = "lhd_synth_const_bits_test",
    size = "small",
    srcs = ["lhd_synth_const_bits_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_q.lib",
        "synth_const_bits.v",
    ],
)

# synth.state_sweep: unobserved registers and register bits leave the mapper's private
# copy (across the hierarchy), proven equivalent to the source by the graph-native LEC.
[
sh_test(
    name = "lhd_state_sweep_test_" + part,
    args = [part],
    size = "small",
    srcs = ["lhd_state_sweep_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_q.lib",
        "reg_merge.v",
        "state_sweep.v",
        "state_sweep_mem.v",
    ],
)

    for part in ["registers", "compile_sweep", "both", "flat", "bsyn", "validation", "merge", "memory", "memory_reset", "memory_compile"]
]

test_suite(
    name = "lhd_state_sweep_test",
    tests = [":lhd_state_sweep_test_" + part for part in ["registers", "compile_sweep", "both", "flat", "bsyn", "validation", "merge", "memory", "memory_reset", "memory_compile"]],
)
# pass.abc.large_flow: a region mapped by the size tier's default flow (large_ge) keeps its
# latches like the built-in flow, so derived-clock and async-reset registers map to DFF cells instead of native flops.
sh_test(
    name = "lhd_abc_large_flow_latches_test",
    size = "small",
    srcs = ["lhd_abc_large_flow_latches_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_mix.v",
        "abc_arst_q.lib",
        "abc_arst_qn.lib",
        "abc_derived_clock.v",
    ],
)

# A latch with a constant enable (never open: a constant; always open: a buffer) is folded before partitioning so it
# never reaches the placer as an unmapped `latch` (LiteX always @(*) shapes).
sh_test(
    name = "lhd_abc_dead_latch_test",
    size = "small",
    srcs = ["lhd_abc_dead_latch_test.sh"],
    data = _FLOW_DATA + [
        "abc_dead_latch.v",
        "abc_latch_q.lib",
    ],
)

# Latches with a constant reset (held asserted or released), enable (held open or shut) or data are simplified
# before mapping (pass/synth rewrite_unplaceable_latches): constants, wires, muxes and plain latch cells, never a
# native latch; lgcheck and the graph LEC prove each netlist against the source.
# A constant reset (async/sync, active-high/low, held asserted/released through an instance tie-off) is folded at
# compile with its polarity applied (pass/cprop fold_constant_resets); graph LEC and lgcheck prove the result.
sh_test(
    name = "lhd_const_reset_fold_test",
    size = "small",
    srcs = ["lhd_const_reset_fold_test.sh"],
    data = _FLOW_DATA + ["const_reset_fold.v"],
)

[sh_test(
    name = "lhd_abc_latch_const_test" + suffix,
    size = "small",
    srcs = ["lhd_abc_latch_const_test.sh"],
    data = _FLOW_DATA + [
        "abc_latch_const.v",
        "abc_latch_q.lib",
    ],
    env = {"MAPPER": mapper},
) for suffix, mapper in _MAPPERS]

# compile.sweep + pass.specialize: the per-definition state sweep lets a constant cross registers without compile.flatten.
sh_test(
    name = "lhd_sweep_hier_const_test",
    size = "small",
    srcs = ["lhd_sweep_hier_const_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_qn.lib",
        "sweep_hier_const.v",
    ],
)

# With synth.clock.derived=true, a register clocked by the output of a module
# instance (NVDLA's `slcg` wrapper around a flop-based clock gate) maps to a DFF cell
# clocked by that instance's output; by default it stays a native flop
# (derived-clock-native).
sh_test(
    name = "lhd_abc_instance_clock_test",
    size = "small",
    srcs = ["lhd_abc_instance_clock_test.sh"],
    data = _FLOW_DATA + [
        "abc_instance_clock.v",
        "//inou/prp:abc_tests",
    ],
)

# A Pyrope `Clock()` gate (a Clock_cell) is spelled `clk & latch` before
# mapping, so abc maps it onto the ICG cell and no Clock_cell reaches STA.
sh_test(
    name = "lhd_clock_cell_icg_test",
    size = "medium",
    srcs = ["lhd_clock_cell_icg_test.sh"],
    data = _FLOW_DATA + [
        "abc_icg_q.lib",
        "//inou/prp:tests/sim/chained_clock_gates.prp",
    ],
)

# Level-sensitive data latches map onto the Liberty's transparent latch cells
# (both enable polarities, a QN-only cell, clear/preset reset latches or a
# folded reset, latches enabled by an ICG output) with two hermetic libraries: graph LEC proves, lgcheck does not refute,
# broken twins refute, and a latch-less library keeps them native.
[sh_test(
    name = "lhd_abc_latch_test" + suffix,
    srcs = ["lhd_abc_latch_test.sh"],
    data = _FLOW_DATA + [
        "abc_icg_q.lib",
        "abc_latch_mix.v",
        "abc_latch_q.lib",
        "abc_latch_qn.lib",
        "abc_latch_rst.prp",
    ],
    env = {"MAPPER": mapper},
) for suffix, mapper in _MAPPERS]

# Sequential tech-mapping (seq=true). Flops cross into ABC as
# latches and return as native flops (name + reset preserved); memories and Sub
# instances are blackbox boundaries. Each region is sequentially LEC-equivalent
# (yosys BMC/induction) to its original-logic twin, plus a negative control.
# One script shares the fixtures; each target selects a distinct regression
# family so debug runs have bounded latency without dropping any mapping mode.
[sh_test(
    name = name + suffix,
    srcs = ["lhd_abc_seq_test.sh"],
    args = [group],
    data = _FLOW_DATA + [
        "abc_async_reset.prp",
        "abc_qn_fanout.prp",
        "abc_qn_twin.prp",
        "abc_resetless_sync.prp",
        "//inou/prp:abc_tests",
    ],
    env = {"MAPPER": mapper},
) for name, group in [
    ("lhd_abc_seq_test", "registers"),
    ("lhd_abc_qn_test", "qn"),
] for suffix, mapper in _MAPPERS]

[sh_test(
    name = "lhd_abc_memory_" + part + "_test",
    srcs = ["lhd_abc_seq_test.sh"],
    args = ["memory_" + part],
    data = _FLOW_DATA + [
        "abc_async_reset.prp",
        "abc_qn_fanout.prp",
        "abc_qn_twin.prp",
        "abc_resetless_sync.prp",
        "//inou/prp:abc_tests",
    ],
    env = {"MAPPER": "abc"},
) for part in ["native", "lowered", "auto", "limited"]]

test_suite(
    name = "lhd_abc_memory_modes_test",
    tests = [":lhd_abc_memory_" + part + "_test" for part in ["native", "lowered", "auto", "limited"]],
)

sh_test(
    name = "lhd_abc_memory_modes_test_bsyn",
    srcs = ["lhd_abc_seq_test.sh"],
    args = ["memory"],
    data = _FLOW_DATA + [
        "abc_async_reset.prp",
        "abc_qn_fanout.prp",
        "abc_qn_twin.prp",
        "abc_resetless_sync.prp",
        "//inou/prp:abc_tests",
    ],
    env = {"MAPPER": "bsyn"},
)

# pass.abc memory=true (explicitly enabled) bit-blast, on the shapes the constant-
# address / per-lane mem_lower rework fixed: a constant-index multi-writer tile
# (32x8 guards on ABC input nodes + mapped cells; 8x8 LEC'd on graphs and
# Verilog against the source memory through gensim cell models), a whole-array
# read_all memory (was refused), memory=false / memory_max_bits keeping a memory
# native, and the wide-constant EQ (`x[3:0] == 8'd100` -> constant 0).
sh_test(
    name = "lhd_abc_memlower_test",
    size = "large",
    srcs = ["lhd_abc_memlower_test.sh"],
    data = _FLOW_DATA + [
        "abc_memall.sv",
        "abc_memtile.sv",
        "//inou/prp:abc_tests",
    ],
    # Ten independent mappings run concurrently, then two LEC queries per
    # fixture. Reserve the fan-out so it does not oversubscribe other tests.
    tags = ["cpu:8"],
)

# pass/lec memory <-> storage-flop bank bridge: a resetless 1rd/1wr register
# file bit-blasted by pass.abc memory=true (one-bit DFF cells on a Q cell, on a
# QN-only cell through the Flop(Not(D)) model, and whole native storage flops
# under register=false) is PROVEN unbounded with cvc5 against its Memory
# through gensim models and emitted Verilog, and the same bank shape with
# a corrupted write address still REFUTES.
sh_test(
    name = "lhd_lec_membank_test",
    size = "medium",
    srcs = ["lhd_lec_membank_test.sh"],
    data = _FLOW_DATA + [
        "lec_membank.sv",
        "lec_membank_multi.sv",
        "//inou/prp:abc_tests",
    ],
)

# Bus-expansion naming standard (core/bus_name.hpp): a register split into
# per-bit DFF cells `rot[i]` round-trips through the emitted netlist Verilog and
# proves unbounded against the original RTL (state pairing regroups the bits);
# D-swapped / D-inverted mutants refute.
sh_test(
    name = "lhd_lec_busbit_test",
    size = "medium",
    srcs = ["lhd_lec_busbit_test.sh"],
    data = _FLOW_DATA + [
        "lec_busbit.sv",
        "//inou/prp:abc_tests",
    ],
)

# Whole-design flatten: `pass.color flat` + pass.abc/pass.partition inline the
# hierarchy into ONE output module (flatten=auto), LEC-proven vs the original;
# flatten=false keeps the classic per-def decomposition.
[sh_test(
    name = "lhd_abc_flat_test" + suffix,
    size = "large",
    srcs = ["lhd_abc_flat_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
    env = {"MAPPER": mapper},
) for suffix, mapper in _MAPPERS]

# Wide native wiring boundaries are demand-driven through ABC: a sparse read
# cannot expand a 4k-bit bus into thousands of PI/readback selector nodes.
sh_test(
    name = "lhd_abc_sparse_boundary_test",
    size = "medium",
    srcs = ["lhd_abc_sparse_boundary_test.sh"],
    data = _FLOW_DATA + [
        "abc_sparse_boundary.prp",
        "//inou/prp:abc_tests",
    ],
)

# A false word-level loop through two pure-comb instances (arbiter
# request/can_grant handshake): bitwidth must bound the per-element output
# reassembly chain, and abc/bsyn must map it LEC-equivalently.
sh_test(
    name = "lhd_synth_false_loop_test",
    size = "small",
    srcs = ["lhd_synth_false_loop_test.sh"],
    data = _FLOW_DATA + [
        "synth_false_loop_arb.sv",
        "//inou/prp:abc_tests",
    ],
)

# Every coloring algorithm (acyclic|cgen|synth|path|mincut|flat) +
# continuous + clear run through the lhd CLI on a real design.
sh_test(
    name = "lhd_color_test",
    size = "large",
    srcs = ["lhd_color_test.sh"],
    data = _FLOW_DATA + ["part_hier.v"],
)

# The --top XXX -> XXX.XXX (file.entity) fallback: commands resolving a top
# against internal graph/unit names accept the bare entity with a
# top-entity-fallback warning; an unresolvable --top still errors (tool diff
# must not read as "identical").
sh_test(
    name = "lhd_top_fallback_test",
    srcs = ["lhd_top_fallback_test.sh"],
    data = _FLOW_DATA + glob(["merge_demo/*"]),
)

# An explicit --top does not lower a non-pub file-scope comb nothing reaches by
# a call (a comptime switch's dead-arm helper): the switched design emits the
# plain design's modules; pub combs, reached helpers, a no---top library
# compile and --top naming the helper itself keep theirs.
sh_test(
    name = "lhd_top_prune_private_comb_test",
    srcs = ["lhd_top_prune_private_comb_test.sh"],
    data = ["//lhd"],
)

# The `lhd tool` lg-side inspector (cat/grep/diff/tree, the filter grammar,
# jsonl, --max) on a real colored design.
sh_test(
    name = "lhd_tool_test",
    size = "large",
    srcs = ["lhd_tool_test.sh"],
    data = _FLOW_DATA + [
        "part_hier.v",
        "tree_hier.prp",
        # Endpoint labelling and the const_bits column (sections 11 and 12).
        "tool_sink_pins.v",
        "tool_const_width.v",
    ],
)

# --set namespace = command path + context-relative key
# abbreviation (all five forms of pass.color.cutoff behave identically).
sh_test(
    name = "lhd_set_path_test",
    size = "large",
    srcs = ["lhd_set_path_test.sh"],
    data = _FLOW_DATA + ["part_hier.v"],
)

# Task 1m — pub/import machinery (the LiveHD docs): pub index
# + __pub wrapper publication, two-invocation and iterate-until-converged
# same-invocation imports, and the failure-mode diagnostics.
sh_test(
    name = "lhd_import_test",
    srcs = ["lhd_import_test.sh"],
    data = _FLOW_DATA,
)

# REGRESSION: a unit that converged in one round of the kernel's import_defer
# loop must not be re-walked by a later round (run for some OTHER blocked
# file). Re-walking is not idempotent: uPass_ssa demotes the unit's private
# `___ssa_N` names into the `__wN` namespace prp_writer emits into generated
# sources, aliasing two variables, after which constprop folds live logic to a
# constant and DCE deletes the real cone. This was the root cause of lhdsuite
# //bench:minion_lec's minion_dcache_miss_handler{,_p1} refutation (fixme.md
# issue 1i): the SAME .prp compiled to 1515 nodes alone and 1476 in-tree.
sh_test(
    name = "upass_converged_rewalk_test",
    size = "medium",
    srcs = ["upass_converged_rewalk_test.sh"],
    data = ["//lhd"],
)

# Task 1m-C — graph-library linker: merge lg: + ln: inputs into a new lg:
# library (one defines `foo`, another imports it as a black box).
sh_test(
    name = "lhd_lg_merge_test",
    srcs = ["lhd_lg_merge_test.sh"],
    data = _FLOW_DATA,
)

# Recompiling into an lg: library that already holds a module: the GraphIO
# declares exactly the source's ports (a renamed port is dropped, not kept next
# to its new name), an unrebuilt instance of a changed interface is refused,
# and pass.partition refuses a two-ports-on-one-id GraphIO with a diagnostic.
sh_test(
    name = "lhd_lg_reuse_io_test",
    srcs = ["lhd_lg_reuse_io_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

# Doc-test for the "Linking libraries (Pyrope + a Verilog black box)" section of
# the usage guide (../docs/docs/livehd/02-usage.md): yosys leaf + Pyrope leaf +
# Pyrope top → linked lg → Verilog.
sh_test(
    name = "lhd_usage_merge_test",
    srcs = ["lhd_usage_merge_test.sh"],
    data = _FLOW_DATA + glob(["merge_demo/*"]),
)

# --reader slang|yosys|yosys-slang|yosys-verilog (slang = direct inou.slang
# SV->LNAST front-end; yosys/yosys-slang = yosys's built-in read_slang). The
# latch leg reuses the shared inou/slang/tests/reader/latch_async.v fixture.
sh_test(
    name = "lhd_reader_test",
    srcs = ["lhd_reader_test.sh"],
    data = _FLOW_DATA + ["trivial.v"],
)

# --config lhd.toml pass-flag defaults (strict TOML subset; CLI flags win).
sh_test(
    name = "lhd_config_test",
    srcs = ["lhd_config_test.sh"],
    data = _FLOW_DATA,
)

# pass.aegraph through the kernel: determinism (tool diff --structural), summary
# line, LEC equality with the rules-off compile, cache key per cost profile.
sh_test(
    name = "lhd_aegraph_test",
    srcs = ["lhd_aegraph_test.sh"],
    data = _FLOW_DATA,
)

# The bit counts, power-of-two tests and first-one loops of Verilog reach one Popcount or h & -h: the rules fire, LEC
# proves the result, and the sums that gain nothing stay.
sh_test(
    name = "lhd_aegraph_count_test",
    srcs = ["lhd_aegraph_count_test.sh"],
    data = [
        "aegraph_count.v",
        "//lhd",
    ],
)

# The e-graph engine folds EVERY fold site (livehd::fold_body): sim refolds, synthesis loop cleanup /
# memory modules / state sweep, the satopt cleanup, the LEC preflight and compile.sweep -- each counted
# through LHD_FOLD_BODY_LOG -- with the results PROVEN and the region cache keyed by cost profile.
sh_test(
    name = "lhd_fold_sites_test",
    size = "large",
    srcs = ["lhd_fold_sites_test.sh"],
    data = _FLOW_DATA + [
        "abc_arst_q.lib",
        "abc_memtile.sv",
        "state_sweep.v",
        "//inou/prp:abc_tests",
        "//inou/prp:tests/sim/loop_roll_carry.prp",
    ],
)

# ECMA-426 source-map egress ([[1f]]-G): .v.map sidecar with sourcesContent,
# in-process and lg:-reload (hash-validated disk recovery + drift rejection).
sh_test(
    name = "lhd_srcmap_test",
    srcs = ["lhd_srcmap_test.sh"],
    data = _FLOW_DATA,
)

# --dump parse|lnast|lg screen debug observables (stderr; stage-forcing).
sh_test(
    name = "lhd_dump_test",
    srcs = ["lhd_dump_test.sh"],
    data = _FLOW_DATA,
)

# --diag-fmt auto|jsonl|pretty: stdout envelope + stderr diagnostic rendering
# (auto = isatty(stdout): pretty on a terminal, jsonl when piped/captured).
sh_test(
    name = "lhd_diag_fmt_test",
    srcs = ["lhd_diag_fmt_test.sh"],
    data = _FLOW_DATA,
)

# ln.cat / ln.diff LNAST debug tools (stdout payload; hhds tree edit distance).
sh_test(
    name = "lhd_ln_tools_test",
    srcs = ["lhd_ln_tools_test.sh"],
    data = _FLOW_DATA,
)

# `lhd list options [REGEX]` / `lhd describe pass.flag` (the --set/--config
# vocabulary from the EPRP label registry) + strict --set/--config validation
# (typo'd pass or flag = usage error, never a silent no-op).
sh_test(
    name = "lhd_list_options_test",
    srcs = ["lhd_list_options_test.sh"],
    data = _FLOW_DATA,
)

# `lhd help X` == `lhd X --help` parity, sub-command-specific pages, and the
# --diag-fmt pretty|jsonl rendering of every help page.
# size=large (900s), not the default medium (300s): the script launches the lhd
# binary ~200 times (every command x help/--help x pretty/jsonl), and a -c dbg
# build spends ~1s per launch on pass registration alone. It measured 289s
# against the 300s medium budget -- 96% of it -- so any addition to the command
# surface tips it into a timeout that says nothing about the help contract.
sh_test(
    name = "lhd_help_test",
    size = "large",
    srcs = ["lhd_help_test.sh"],
    data = ["//lhd"],
    # Distinct help invocations are prefetched 8 at a time.
    tags = ["cpu:4"],
)

# Standard compilation (pass.cprop + pass.bitwidth): cell-type mix LEC'd against the
# source, recipe provenance in --result-json, and the memory sizing path.
sh_test(
    name = "lhd_bitwidth_test",
    size = "large",
    srcs = ["lhd_bitwidth_test.sh"],
    data = _FLOW_DATA + [
        "bw_mem.v",
        "bw_mix.v",
    ],
)

# The fluid flop cell (graph/fflop.hpp): a Verilog pipeline of tech/rtl/fluid fflop
# instances vs the Pyrope fluid stages of a `fflop=true` body pair 100% in
# semdiff and are LEC PROVEN; `lhd pass fflop` is proved equal to its input and
# emits through the expansion; a mutant fflop is refuted.
# Owner ruling 2026-12-02: `fluid p = f(…)` with a comb f is `fluid stage[1] p = f(…)`.
sh_test(
    name = "lhd_fluid_comb_bind_test",
    srcs = ["lhd_fluid_comb_bind_test.sh"],
    data = [
        "fluid_comb_bind.prp",
        "//lhd",
    ],
)

# 06d "Protocol checks": a token held under `valid and retry` keeps its payload (lhd sim).
sh_test(
    name = "lhd_fluid_stable_test",
    srcs = ["lhd_fluid_stable_test.sh"],
    data = [
        "fluid_stable_bad.prp",
        "fluid_stable_good.prp",
        "fluid_stable_raw.prp",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_fflop_test",
    srcs = ["lhd_fflop_test.sh"],
    data = [
        "fflop_pipe.prp",
        "fflop_pipe.v",
        "//inou/prp:abc_tests",
        "//lhd",
        "//tech/rtl/fluid:fluid_rtl",
    ],
)

# `lhd sim --set sim.fuzz.lambda`, the generated randomized harness for a fluid or pipe lambda
# (random valid/retry, in-order scoreboard against a reference, located first mismatch, reproducible seed), and
# `--set sim.fluid.jitter`, random legal holds in every fluid flop that expose latency assumptions.
sh_test(
    name = "lhd_sim_fluid_fuzz_test",
    srcs = ["lhd_sim_fluid_fuzz_test.sh"],
    data = [
        "fluid_fuzz.prp",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_sim_fluid_jitter_test",
    srcs = ["lhd_sim_fluid_jitter_test.sh"],
    data = [
        "fluid_fuzz.prp",
        "//lhd",
    ],
)

# Single-use equal-width Set_mask chains share one emitted procedural
# accumulator. This avoids quadratic full-width copies in downstream Yosys.
sh_test(
    name = "lhd_setmask_chain_emit_test",
    srcs = ["lhd_setmask_chain_emit_test.sh"],
    data = _FLOW_DATA + [
        "setmask_chain_cycle.sv",
        "setmask_chain_emit.prp",
    ],
)

# `--emit-dir pyrope:DIR` re-emission of a construct-rich source: the
# coalescer upass per-op hooks (toln consumer present) + pass.prp_writer
# unit emission, with the verifier discharging every cassert. One target per
# script section keeps each under the test time budget.
[
    sh_test(
        name = "lhd_prp_writer_test" if section == "emit" else "lhd_prp_writer_" + section + "_test",
        srcs = ["lhd_prp_writer_test.sh"],
        args = [section],
        data = _FLOW_DATA + ["writer_rich.prp"],
    )
    for section in [
        "emit",
        "roundtrip_a",
        "roundtrip_b",
        "cgen",
    ]
]

# `lhd pyrope lsp` scripted JSON-RPC session over stdio: initialize negotiation,
# didOpen/didChange/didSave/didClose, pull diagnostics on a broken buffer,
# MethodNotFound, and clean shutdown/exit.
sh_test(
    name = "lhd_lsp_test",
    srcs = ["lhd_lsp_test.py"],
    data = ["//lhd"],
)

# `lhd pyrope fmt` — the Pyrope source formatter (prpfmt). Stdout default,
# idempotence, -i in-place (and its no-op on formatted input), --indent, the
# ai (default) / human --mode layouts and --width, a clean parse-error exit,
# the argument guards, and the `pyrope lsp` alias.
sh_test(
    name = "lhd_fmt_test",
    srcs = ["lhd_fmt_test.sh"],
    data = ["//lhd"],
)

# Tree-sitter style analysis: repeated blocks, partial parses, and diagnostics.
sh_test(
    name = "lhd_style_test",
    srcs = ["lhd_style_test.py"],
    data = ["//lhd"],
)

# Kernel debug observables: --dump lg (multi-graph stderr dump), --verbose
# (step-log mirroring), --depfile (make-style prerequisites).
sh_test(
    name = "lhd_debug_obs_test",
    size = "large",
    srcs = ["lhd_debug_obs_test.sh"],
    data = _FLOW_DATA + ["bw_mix.v"],
)

# `compile --unused-inputs FILE` (Bazel unused_inputs_list): declared source
# positionals absent from the compiled closure, one cwd-relative path per
# line. Positive case = a .sv outside the --top hierarchy; pyrope roots are
# always compiled (empty list); the file is created even when empty.
sh_test(
    name = "lhd_unused_inputs_test",
    srcs = ["lhd_unused_inputs_test.sh"],
    data = ["//lhd"],
)

# An --emit-dir may not name one of the run's own IR inputs. An emission
# replaces the directory (declaration file rewritten in full, stale bodies
# pruned), so aliasing an input destroyed it in place while still exiting 0.
sh_test(
    name = "emit_dir_alias_test",
    srcs = ["emit_dir_alias_test.sh"],
    data = ["//lhd"],
)

# Formal obligations across a module boundary: a submodule's `assume(a==3)` on an
# input is discharged (or refuted) by what the PARENT binds, not by the submodule
# in isolation. Case 3 (a parent that violates the assume must FAIL) is what
# keeps the test honest — without it, never checking anything would look correct.
sh_test(
    name = "hier_property_test",
    srcs = ["hier_property_test.sh"],
    data = ["//lhd"],
)

# pass.formal's TOTAL question budget (compile.formal.question_budget): property
# checking is otherwise unbounded compile time. It must BIND (a tiny budget stops
# discharging obligations) and DEGRADE SOUNDLY (an exhausted budget defers to
# runtime checks and still compiles), read against the default-budget baseline.
sh_test(
    name = "formal_budget_test",
    srcs = ["formal_budget_test.sh"],
    data = ["//lhd"],
)

# The hierarchy contract preflight's occurrence census must not run (and burn
# the formal budget, making which checks get proven load-dependent) on a design
# with no assume; an assume deep in the hierarchy is still discharged.
sh_test(
    name = "formal_census_budget_test",
    srcs = ["formal_census_budget_test.sh"],
    data = ["//lhd"],
)

# Design-body assumptions constrain the existing hierarchical LEC translation.
# Assumption-bearing child cones stay transparent until box-boundary contracts
# exist; contradictory unchecked contracts are rejected as vacuous.
[
sh_test(
    name = "lec_design_assume_test_" + part,
    args = [part],
    srcs = ["lec_design_assume_test.sh"],
    data = ["//lhd"],
)

    for part in ["hierarchy", "checked_impl", "checked_ref", "sanctioned", "library", "contradictory"]
]

test_suite(
    name = "lec_design_assume_test",
    tests = [":lec_design_assume_test_" + part for part in ["hierarchy", "checked_impl", "checked_ref", "sanctioned", "library", "contradictory"]],
)
# A structural RCA with an unchecked carry_in==true top contract must match
# a flat +1 adder in both hierarchical LEC and verify.  Removing the contract
# must refute both flows.
sh_test(
    name = "formal_assume_rca_test",
    srcs = ["formal_assume_rca_test.sh"],
    data = ["//lhd"],
)

# SAT learned-clause reduction and exhaustive mapped quadratic simulation.
sh_test(
    name = "lhd_abc_fraig_test",
    size = "large",
    srcs = ["lhd_abc_fraig_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

# Gate-level sim of a mapped netlist that reads a wide bus through the shared
# pass.synth input splitter (an unstamped splitter input once simulated as 0).
sh_test(
    name = "lhd_gate_sim_wide_bus_test",
    size = "medium",
    srcs = ["lhd_gate_sim_wide_bus_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

# A Memory whose write port 0 is clockless (a continuous assign to one entry of
# an always_ff register file) emits through cgen with the shared clock, and
# synthesizes (abc + bsyn) to a netlist LEC-proven against the design.
sh_test(
    name = "lhd_mem_clockless_port_test",
    size = "medium",
    srcs = ["lhd_mem_clockless_port_test.sh"],
    data = _FLOW_DATA + [
        "mem_clockless_port.sv",
        "//inou/prp:abc_tests",
    ],
)

sh_test(
    name = "lhd_constant_table_test",
    size = "medium",
    srcs = ["lhd_constant_table_test.sh"],
    data = _FLOW_DATA,
)

sh_test(
    name = "lhd_macro_declarations_test",
    size = "large",
    srcs = ["lhd_macro_declarations_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

# A Liberty bundle (multi-bit cell) is one scalar port per member: the instance binds through
# the slang reader, survives mapping and is timed through its member arcs.
sh_test(
    name = "lhd_liberty_bundle_test",
    size = "medium",
    srcs = ["lhd_liberty_bundle_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

sh_test(
    name = "lhd_abc_clock_edges_test",
    size = "large",
    srcs = ["lhd_abc_clock_edges_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

sh_test(
    name = "lhd_loop_cleanup_test",
    size = "large",
    srcs = ["lhd_loop_cleanup_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

sh_test(
    name = "lhd_parameter_array_test",
    size = "large",
    srcs = ["lhd_parameter_array_test.sh"],
    data = _FLOW_DATA,
)

# Critical-path ware trials, rollback, explicit selectors and mapped LEC: one
# target per independent section of lhd_ware_test.sh (see its usage).
_WARE_SECTIONS = [
    "area",
    "timed",
    "small",
    "hier",
    "seq",
    "mulshr",
]

[
    sh_test(
        name = "lhd_ware_" + section + "_test",
        size = "medium",
        srcs = ["lhd_ware_test.sh"],
        args = [section],
        data = _FLOW_DATA + ["//inou/prp:abc_tests"],
    )
    for section in _WARE_SECTIONS
]

test_suite(
    name = "lhd_ware_test",
    tests = ["lhd_ware_" + section + "_test" for section in _WARE_SECTIONS],
)

sh_test(
    name = "lhd_hotmux_pairs_smoke",
    size = "large",  # 3 compiles + 2 LECs + a slop AND an llvm simulator build
    srcs = ["lhd_hotmux_pairs_smoke.sh"],
    data = [
        "//inou/prp:equiv_tests",
        "//lhd",
    ],
    # The two simulator builds run concurrently; each saturates ~2 cores
    # (drv.cpp is one serial TU and dominates), so reserve 4.
    tags = ["cpu:4"],
)

sh_test(
    name = "lhd_synth_parallel_smoke",
    size = "large",
    srcs = ["lhd_synth_parallel_smoke.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
)

sh_test(
    name = "lhd_abc_boundary_parallel_smoke",
    size = "large",
    srcs = ["lhd_abc_boundary_test.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
    env = {"ABC_TEST_THREADS": "2"},
)

# Keep cross-mode identity checks separate from the two simulation legs. The
# default leg is memory=auto, which folds these small memories exactly like
# memory=true, so no separate memory=true simulation leg (the identities leg
# still synthesizes and LECs default/false/true).
# Each leg retains its mapped-netlist LEC while avoiding repeated synthesis.
[sh_test(
    name = "lhd_memory_hierarchy_test" + suffix,
    size = "medium",
    srcs = ["lhd_memory_hierarchy_test.sh"],
    data = _FLOW_DATA + [
        "//inou/prp:abc_tests",
        "//tools:native_sim.py",
        "//tech:cgen_memory_rtl",
    ],
    env = {"NATIVE_MODE": mode},
) for suffix, mode in [
    ("", "default"),
    ("_native", "false"),
    ("_identities", "identities"),
]]

sh_test(
    name = "lhd_ware_options_smoke",
    size = "large",
    srcs = ["lhd_ware_options_smoke.sh"],
    data = _FLOW_DATA + ["//inou/prp:abc_tests"],
    # ~70 independent single-threaded synth/lec runs, driven 8 at a time.
    # Reserve the fan-out so the pool does not oversubscribe concurrent tests.
    tags = ["cpu:8"],
)

sh_test(
    name = "lhd_ln_generic_test",
    srcs = ["lhd_ln_generic_test.sh"],
    data = _FLOW_DATA,
)

sh_test(
    name = "lec_tuple_register_test",
    size = "medium",
    srcs = ["lec_tuple_register_test.sh"],
    data = [
        "//inou/prp:generic_tuple_register_fixture",
        "//lhd",
    ],
)

# Loop accumulator chains: reassociated per region, balanced, proven (abc + bsyn).
sh_test(
    name = "lhd_synth_loop_reassoc_test",
    size = "medium",
    srcs = ["lhd_synth_loop_reassoc_test.sh"],
    data = _FLOW_DATA + [
        "synth_loop_accum.prp",
        "//inou/prp:abc_tests",
    ],
)

sh_test(
    name = "lhd_abc_loop_test",
    size = "medium",
    srcs = ["lhd_abc_loop_test.sh"],
    data = _FLOW_DATA + [
        "//inou/prp:abc_tests",
        "//inou/prp:tests/sim/loop_roll_carry.prp",
    ],
)

# sim.tune.* knobs are speed-only: an ICG-gated design must pass with the same
# per-test end_digest at live_words 256 / 1 / 2 and with dirty gating. At
# live_words=1 the ICG latch and the flop whose commit guard reads its `_din`
# land in different colors; the latch kept a guarded `_din` store and the flop
# read it stale (SILENT miscompile, 2026-09-18). Inline fixture: just //lhd.
# Each comparison executes its own clean baseline and all four regressions.
_LIVE_WORD_COMPARISONS = ["1", "2", "1_dirty", "256_dirty"]

_LIVE_WORD_ROOTS = ["lw_icg_top", "lwc_icg_top", "lwf_icg", "lwr_icg"]

sh_test(
    name = "readmem_clockless_smoke",
    srcs = ["readmem_clockless_smoke.sh"],
    data = ["//lhd"],
)

[
sh_test(
    name = "readmem_" + part + "_smoke",
    srcs = ["readmem_smoke.sh"],
    args = [part],
    data = [
        "//inou/prp:abc_tests",
        "//lhd",
    ],
)

    for part in ["runtime", "forwarding", "external"]
]

test_suite(
    name = "readmem_smoke",
    tests = [":readmem_" + part + "_smoke" for part in ["runtime", "forwarding", "external"]],
)
sh_test(
    name = "readmem_imports_smoke",
    srcs = ["readmem_smoke.sh"],
    args = ["imports"],
    data = ["//lhd"],
)

sh_test(
    name = "readmem_slang_smoke",
    srcs = ["readmem_smoke.sh"],
    args = ["slang"],
    data = ["//lhd"],
)

# Runtime simulation arguments and typed signature defaults share one parser.
sh_test(
    name = "plusargs_smoke",
    srcs = ["plusargs_smoke.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "slang_plusargs_smoke",
    srcs = ["slang_plusargs_smoke.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "lhd_sim_pure_loop_test",
    size = "small",
    srcs = ["lhd_sim_pure_loop_test.sh"],
    data = [
        "lhd_sim_pure_loop.prp",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_sim_pure_loop_test_observed",
    size = "small",
    srcs = ["lhd_sim_pure_loop_test.sh"],
    args = ["observed"],
    data = [
        "lhd_sim_pure_loop.prp",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_sim_pure_loop_test_embedded",
    size = "small",
    srcs = ["lhd_sim_pure_loop_test.sh"],
    args = ["embedded"],
    data = [
        "lhd_sim_embedded_loop.prp",
        "lhd_sim_pure_loop.prp",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_sim_pure_loop_test_nested",
    size = "small",
    srcs = ["lhd_sim_pure_loop_test.sh"],
    args = ["nested"],
    data = [
        "lhd_sim_nested_loop.prp",
        "lhd_sim_pure_loop.prp",
        "//lhd",
    ],
)

sh_test(
    name = "sim_unknown_outputs_llvm",
    size = "large",
    srcs = ["sim_unknown_outputs_test.sh"],
    data = [
        "sim_unknown_outputs.prp",
        "//lhd",
    ],
)

# One target per verilog_sim/<case>.v. A new fixture is one new <case>.v + <case>_tb.prp pair, picked up by the glob.
_VERILOG_SIM_CASES = [
    f[len("verilog_sim/"):-len(".v")]
    for f in glob(["verilog_sim/*.v"])
]

[
    sh_test(
        name = "verilog_sim_parity_" + case,
        size = "medium",
        srcs = ["verilog_sim_parity_test.sh"],
        args = [case],
        data = [
            "verilog_sim/%s.v" % case,
            "verilog_sim/%s_tb.prp" % case,
            "//lhd",
        ],
        env = {"LHD": "lhd/lhd"},
    )
    for case in _VERILOG_SIM_CASES
]

test_suite(
    name = "verilog_sim_parity_test",
    tests = ["verilog_sim_parity_" + case for case in _VERILOG_SIM_CASES],
)

# One target per fixture.
_SIM_WARN_CASES = [
    "div",
    "mem",
    "vmem",
    "invalid",  # residual invalid-read checks fail the test
    "pipe",  # A pipe token lost in a fluid body fails the test
    "fluidreq",  # A fluid request's payload, `and` order
    "collision",  # A read of an ordering="none" memory at an address it writes fails the test
    "assert",  # A false assert of the design fails the test
    "stop",  # sim.stop_after_fail: the cycles a test runs after its first failure
]

[
    sh_test(
        name = "sim_warn_undefined_" + case,
        size = "medium",
        srcs = ["sim_warn_undefined_test.sh"],
        args = [case],
        data = glob([
            "sim_warn_undefined/*.v",
            "sim_warn_undefined/*.sv",
            "sim_warn_undefined/*.prp",
        ]) + ["//lhd"],
        env = {"LHD": "lhd/lhd"},
    )
    for case in _SIM_WARN_CASES
]

# The LNAST sim flow: a clean `latch & clk` clock gate runs, a glitchy one is declined, and memories
# with non-zero images reload on reset in each state layout.
sh_test(
    name = "sim_lnast_gate_image_test",
    size = "medium",
    srcs = ["sim_lnast_gate_image_test.sh"],
    data = glob([
        "sim_lnast_gate_image/*.v",
        "sim_lnast_gate_image/*.prp",
    ]) + ["//lhd"],
    env = {"LHD": "lhd/lhd"},
)

sh_test(
    name = "sim_mem_port_clocks_test",
    size = "medium",
    srcs = ["sim_mem_port_clocks_test.sh"],
    data = ["//lhd"],
    env = {"LHD": "lhd/lhd"},
)

test_suite(
    name = "sim_warn_undefined_test",
    tests = ["sim_warn_undefined_" + case for case in _SIM_WARN_CASES],
)

sh_test(
    name = "lhd_clock_buffer_smoke",
    size = "small",
    srcs = ["lhd_clock_buffer_smoke.py"],
    data = [
        "abc_icg_q.lib",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_fanmap_smoke",
    size = "small",
    srcs = ["lhd_fanmap_smoke.py"],
    args = select({
        "//lhd:debug_build": ["debug"],
        "//conditions:default": ["release"],
    }),
    data = [
        "abc_icg_q.lib",
        "//inou/lefdef:test_data",
        "//inou/prp:abc_tests",
        "//lhd",
    ],
    tags = ["pnr-full"],
)

sh_test(
    name = "lhd_synth_attributes_smoke",
    size = "medium",
    srcs = ["lhd_synth_attributes_smoke.py"],
    data = [
        "//inou/prp:abc_tests",
        "//lhd",
    ],
    tags = ["pnr-full"],
)

# A nested color is a submodule of its parent color (pass/partition/nest_regions.hpp):
# hierarchy, LEC, and a warm rerun that reuses both regions and nests them identically.
sh_test(
    name = "lhd_nested_color_test",
    size = "small",
    srcs = ["lhd_nested_color_test.sh"],
    data = [
        "//inou/prp:abc_tests",
        "//lhd",
    ],
)

sh_test(
    name = "cvc5_profiles_smoke",
    size = "small",
    srcs = ["cvc5_profiles_smoke.py"],
    data = ["//lhd"],
)

sh_test(
    name = "lhd_io_resynth_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_io_resynth_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

py_test(
    name = "lhd_io_layers_smoke",
    size = "small",
    srcs = ["lhd_io_layers_smoke.py"],
    legacy_create_init = 0,
    data = ["//tech/lhdfake2n:base", "//lhd"],
)

sh_test(
    name = "lhd_rcx_smoke",
    size = "small",
    srcs = ["lhd_rcx_smoke.py"],
    data = ["//tech/lhdfake2n:base", "//lhd"],
)

sh_test(
    name = "lhd_route_stage_smoke",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_route_stage_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_arrival_credit_smoke",
    size = "small",
    srcs = ["lhd_arrival_credit_smoke.py"],
    data = ["//tech/lhdfake2n:base", "//lhd"],
)

sh_test(
    name = "lhd_retime_smoke",
    size = "small",
    srcs = ["lhd_retime_smoke.py"],
    data = ["//tech/lhdfake2n:base", "//tech/lhdfake2n:sized", "//lhd"],
)

sh_test(
    name = "lhd_sizing_kept_smoke",
    size = "small",
    srcs = ["lhd_sizing_kept_smoke.py"],
    data = ["//tech/lhdfake2n:base", "//lhd"],
)

sh_test(
    name = "lhd_sizing_schedule_smoke",
    size = "small",
    srcs = ["lhd_sizing_schedule_smoke.py"],
    data = ["//tech/lhdfake2n:base", "//tech/lhdfake2n:sized", "//lhd"],
)

sh_test(
    name = "lhd_late_realization_smoke",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_late_realization_smoke.py"],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_route_hold_smoke",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_route_hold_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_route_unroutable_smoke",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_route_unroutable_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_flow_steps_smoke",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_flow_steps_smoke.py"],
    data = [
        "//tech/lhdfake2n:base",
        "//lhd",
    ],
)

# Flow steps, group 3 (route and after): --from/--only at detail_router.route, .timing, .post_size, .hold_repair and
# physical_cache.store give the uninterrupted run's files and QoR.
sh_test(
    name = "lhd_flow_steps_route_smoke",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_flow_steps_route_smoke.py"],
    data = [
        "//tech/lhdfake2n:base",
        "//lhd",
    ],
)

# A windowed macro move from the final_plan.clock_tree checkpoint, its matched control and the refusals.
sh_test(
    name = "lhd_window_edit_smoke",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_window_edit_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# Flow steps, group 2 (placement boundaries): restarts at final_plan.clock_tree and global_router give the
# uninterrupted run's DEFs, timing and QoR (pass/place/placed_checkpoint.hpp).
sh_test(
    name = "lhd_flow_steps_placed_smoke",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_flow_steps_placed_smoke.py"],
    data = [
        "//tech/lhdfake2n:base",
        "//lhd",
    ],
)

# A placed run keeps the netlist of a synthesis-only run, with its buffers, and sizes it for the placed wires.
sh_test(
    name = "lhd_placed_sizing_smoke",
    size = "small",
    srcs = ["lhd_placed_sizing_smoke.py"],
    args = select({
        "//:without_abc": ["bsyn"],
        "//conditions:default": ["abc"],
    }),
    data = [
        "//tech/lhdfake2n:base",
        "//lhd",
    ],
)

# synth.fanout.max in the routed layout, with each of the options that take the buffer trees away from the global route.
sh_test(
    name = "lhd_fanout_delivery_smoke",
    size = "small",
    srcs = ["lhd_fanout_delivery_smoke.py"],
    data = [
        "//tech/lhdfake2n:base",
        "//lhd",
    ],
)

# The defaults in the option tables of the placer document.
sh_test(
    name = "lhd_placer_doc_smoke",
    size = "small",
    srcs = ["lhd_placer_doc_smoke.py"],
    data = [
        "//:docs/placer.html",
        "//lhd",
    ],
)

# The sizing steps after the global route on dies with few free sites, with two-row registers and beside an estimated memory.
sh_test(
    name = "lhd_placed_sizing_room_smoke",
    size = "small",
    srcs = ["lhd_placed_sizing_room_smoke.py"],
    data = [
        "//tech/lhdfake2n:sized",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_route_pin_capacity_smoke",
    size = "small",
    srcs = ["lhd_route_pin_capacity_smoke.py"],
    data = [
        "//tech/lhdfake2n:sized",
        "//lhd",
    ],
)

# The defaults that work on the clock tree and on the strengths after the global route: each alone changed, and where a run has nothing
# for them.
sh_test(
    name = "lhd_route_defaults_smoke",
    size = "small",
    srcs = ["lhd_route_defaults_smoke.py"],
    data = [
        "//tech/lhdfake2n:sized",
        "//lhd",
    ],
)

# Two fixed memories leave less room outside their margins than the logic needs: the global route opens the margins, and the later
# steps keep them open.
sh_test(
    name = "lhd_open_margins_smoke",
    size = "small",
    srcs = ["lhd_open_margins_smoke.py"],
    data = [
        "//tech/lhdfake2n:base",
        "//lhd",
    ],
)

# Flow steps, group 4 (front end and early placement): restarts at fp_plan.boundary_resynth, final_plan.virtual_buffers,
# final_plan.optimize, the restart point of a step without its own entry, and the front-end rerun.
sh_test(
    name = "lhd_flow_steps_rest_smoke",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_flow_steps_rest_smoke.py"],
    data = [
        "//tech/lhdfake2n:base",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_calibration_smoke",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_calibration_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

[sh_test(
    name = "lhd_place_difficulties_smoke" + suffix,
    args = [group],
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_place_difficulties_smoke.py"],
    data = [
        "//tech/lhdfake2n:base",
        "//lhd",
    ],
) for suffix, group in [("", "core"), ("_route", "route"), ("_memories", "memories")]]

sh_test(
    name = "lhd_area_retry",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_area_retry.py"],
    data = [
        "//tech/lhdfake2n:base",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_place_learn_smoke",
    size = "small",
    shard_count = 2,
    timeout = "moderate",
    srcs = ["lhd_place_learn_smoke.py"],
    data = [
        "//tech/lhdfake2n:base",
        "//lhd",
    ],
)

[sh_test(
    name = "lhd_color_density" + suffix + "_smoke",
    args = [mode],
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_color_density_smoke.py"],
    data = [
        "//tech/lhdfake2n:base",
        "//lhd",
    ],
) for suffix, mode in [("", "replan"), ("_reuse", "local"), ("_auto", "auto"), ("_sample", "sample")]]

[sh_test(
    name = "lhd_route_legal_verdict_smoke" + suffix,
    args = [group],
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_route_legal_verdict_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
) for suffix, group in [("", "capacity"), ("_search", "search"), ("_detail", "detail")]]

sh_test(
    name = "lhd_color_resynth_smoke",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_color_resynth_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
    tags = ["pnr-full"],
)

sh_test(
    name = "lhd_size_explicit_cells_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_size_explicit_cells_smoke.py"],
    args = select({
        "//:without_abc": ["bsyn"],
        "//conditions:default": ["abc"],
    }),
    data = ["//tech/lhdfake2n:base", "//lhd"],
)

sh_test(
    name = "lhd_user_cell_resynth_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_user_cell_resynth_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_placement_timing_defaults_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_placement_timing_defaults_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_unplaced_wire_smoke",
    size = "small",
    srcs = ["lhd_unplaced_wire_smoke.py"],
    data = ["//tech/lhdfake2n:base", "//lhd"],
)

# The options of the timer (default arcs, effective load, clock credit) reach the synthesis report, its cache and placement.
sh_test(
    name = "lhd_timing_model_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_timing_model_smoke.py"],
    data = ["//tech/lhdfake2n:base", "//lhd"],
)

# Exercise SDC loops, multiple clocks, exceptions and driving cells through both placement timers.
sh_test(
    name = "lhd_fast_timing_sdc_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_fast_timing_sdc_smoke.py"],
    data = [
        "//tech/lhdfake2n:base",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_gui_explore_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_gui_explore_smoke.py"],
    data = ["//inou/lefdef:test_data", "//lhd:lhd_gui_fixture"],
    tags = ["pnr-full"],
)

sh_test(
    name = "lhd_gui_agent_workflows_smoke",
    args = ["--agent-workflows"],
    size = "small",
    timeout = "short",
    srcs = ["lhd_gui_explore_smoke.py"],
    data = ["//inou/lefdef:test_data", "//lhd:lhd_gui_fixture"],
    tags = ["pnr-full"],
)

sh_test(
    name = "lhd_gui_joined_metadata_smoke",
    args = ["--joined-metadata"],
    size = "small",
    timeout = "short",
    srcs = ["lhd_gui_explore_smoke.py"],
    data = ["//inou/lefdef:test_data", "//lhd:lhd_gui_fixture"],
)

sh_test(
    name = "lhd_gui_native_continuation_smoke",
    args = ["--native-gp"],
    size = "small",
    timeout = "short",
    srcs = ["lhd_gui_explore_smoke.py"],
    data = ["//inou/lefdef:test_data", "//lhd:lhd_gui_fixture"],
)

sh_test(
    name = "lhd_gui_snapshot_smoke",
    args = ["--snapshot"],
    size = "small",
    timeout = "short",
    srcs = ["lhd_gui_explore_smoke.py"],
    data = ["//inou/lefdef:test_data", "//lhd:lhd_gui_fixture"],
)

sh_test(
    name = "lhd_gui_unavailable_timing_smoke",
    args = ["--unavailable-timing"],
    size = "small",
    timeout = "short",
    srcs = ["lhd_gui_explore_smoke.py"],
    data = ["//inou/lefdef:test_data", "//lhd:lhd_gui_fixture"],
)

sh_test(
    name = "lhd_gui_lifecycle_smoke",
    size = "small",
    timeout = "short",
    args = ["--lifecycle"],
    srcs = ["lhd_gui_explore_smoke.py"],
    data = ["//inou/lefdef:test_data", "//lhd:lhd_gui_fixture"],
)

sh_test(
    name = "lhd_gui_memory_limit_smoke",
    size = "small",
    timeout = "short",
    args = ["--memory-limit"],
    srcs = ["lhd_gui_explore_smoke.py"],
    data = ["//inou/lefdef:test_data", "//lhd:lhd_gui_fixture"],
)

sh_test(
    name = "lhd_gui_session_memory_smoke",
    size = "small",
    timeout = "short",
    args = ["--session-memory-limit"],
    srcs = ["lhd_gui_explore_smoke.py"],
    data = ["//inou/lefdef:test_data", "//lhd:lhd_gui_fixture"],
)

sh_test(
    name = "lhd_gui_disk_limit_smoke",
    size = "small",
    timeout = "short",
    args = ["--disk-limit"],
    srcs = ["lhd_gui_explore_smoke.py"],
    data = ["//inou/lefdef:test_data", "//lhd:lhd_gui_fixture"],
)

# timeline checkpoints and "replay from here" with edited flags (the process re-executes).
sh_test(
    name = "lhd_gui_timeline_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_gui_timeline_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# `area` moves one edge of the core; the flow restarts with the new die/core and replays the pins.
sh_test(
    name = "lhd_gui_area_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_gui_area_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# `fork` extracts a region of the placement as a design of its own, run in a child session.
sh_test(
    name = "lhd_gui_fork_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_gui_fork_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd:lhd_gui_fixture",
    ],
)

# The `regions` layer: the region mesh and the boundary-pin crossings of its borders.
sh_test(
    name = "lhd_gui_regions_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_gui_regions_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# A failing run is shown in the page and the server stays up until the user exits.
sh_test(
    name = "lhd_gui_failure_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_gui_failure_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# register cells (clocked) are flagged and named; the timeline records one snapshot per GP poll.
sh_test(
    name = "lhd_gui_register_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_gui_register_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
        "//tools:lhd_gui",
    ],
)

# draggable floorplan centroids.
sh_test(
    name = "lhd_gui_centroid_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_gui_centroid_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
    tags = ["pnr-full"],
)

# lhd synth --gui pause/pin/finish over HTTP, the action trace and its batch replay.
sh_test(
    name = "lhd_gui_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_gui_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_placement_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_placement_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# An x constant on a physical net (an undriven RTL signal that mapping kept) is refused unless
# synth.place.unknown_const=zero ties it low.
sh_test(
    name = "lhd_placement_unknown_const_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_placement_unknown_const_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# synth.place.reset_fanout: every flat reset net with many loads is dealt out through a buffer tree
# before placement; bounded, LEC-proven on the placed netlist, on by default (32), 0 turns it off.
# Synthesis buffers are preserved by default; explicit buffer_cleanup=auto removes
# them before placement only when synth.place.resize rebuilds buffering later.
sh_test(
    name = "lhd_placement_buffer_cleanup_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_placement_buffer_cleanup_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

[
    sh_test(
        name = "lhd_power_on_reset_" + mapper,
        size = "small",
        srcs = ["lhd_power_on_reset_smoke.py"],
        args = [mapper],
        data = [
            "sky130_fixture.py",
            "sky130hd_dfbbp_1.lef.part",
            "sky130hd_dfbbp_1.lib.part",
            "//inou/lefdef:test_data",
            "//lhd",
        ],
        target_compatible_with = select({
            "//:without_abc": ["@platforms//:incompatible"],
            "//conditions:default": [],
        }) if mapper == "abc" else [],
    )
    for mapper in ["bsyn", "abc", "errors"]
]

sh_test(
    name = "lhd_placement_reset_tree_smoke",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_placement_reset_tree_smoke.py"],
    data = [
        "sky130_fixture.py",
        "sky130hd_dfbbp_1.lef.part",
        "sky130hd_dfbbp_1.lib.part",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_placement_pcrs_smoke",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_placement_pcrs_smoke.py"],
    shard_count = 4,
    data = [
        "sky130_fixture.py",
        "sky130hd_dfbbp_1.lef.part",
        "sky130hd_dfbbp_1.lib.part",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# BSYN on gated clocks whose gate and registers sit in different
# definitions (NVDLA's negedge-flop CKLNQD12, a latch gate through a port): the
# mapped netlists prove and a gate moved to the other phase refutes.
sh_test(
    name = "lhd_lec_gated_clock_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_lec_gated_clock_smoke.py"],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_lec_pcrs_gate_edits",
    size = "small",
    timeout = "short",
    srcs = ["lhd_lec_pcrs_gate_edits.py"],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# pass/tmap: the logic mapped by the LiveHD mapper with no ABC
# step, timed, restored from the mapped-region cache and LEC-proven against the source.
sh_test(
    name = "lhd_tmap_native_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_tmap_native_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# synth.covers: a synthesis-only run that misses its SDC maps the mapper's alternative recipes and keeps the best one,
# with both mappers; off, a met period and a user-set option map fewer; the kept netlist is LEC-proven.
sh_test(
    name = "lhd_synth_covers_smoke",
    size = "small",
    timeout = "moderate",
    srcs = ["lhd_synth_covers_smoke.py"],
    shard_count = 2,  # one per mapper
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# The workdir physical record (pass/synth/physical_record.hpp): a placed run with the native
# mapper records what it measured at the mapped roots, and the same logic mapped again takes the measured wires.
sh_test(
    name = "lhd_tmap_record_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_tmap_record_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# Cone restructuring on the incremental timer (pass/place/resynthesize.cpp): with the shared
# targets and the native mapper, the fanout-free cones of the targets are planned on the what-if timer of the final
# placement, and a kept cone is spliced, confirmed and proved. sky130hd_comb7.*.part adds seven combinational cells
# to the fixture library (copied unchanged from the OpenROAD-flow-scripts sky130hd platform, SkyWater PDK, Apache-2.0):
# with the seven fixture cells alone the mapper has no other cone to offer.
sh_test(
    name = "lhd_tmap_resynth_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_tmap_resynth_smoke.py"],
    data = [
        "sky130_fixture.py",
        "sky130hd_comb7.lef.part",
        "sky130hd_comb7.lib.part",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# BSYN keeps a memory one native block, native stage timing runs through its proxy macro, and the
# placed netlist names every register after its source state:
# lhd lec pairs them by name (no unpaired state) and proves them PROVEN-full.
sh_test(
    name = "lhd_bsyn_memory_lec_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_bsyn_memory_lec_smoke.py"],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_placement_smoke_bsyn",
    size = "small",
    timeout = "short",
    srcs = ["lhd_placement_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
    env = {"MAPPER": "bsyn"},
    tags = ["pnr-full"],
)

sh_test(
    name = "lhd_sim_hotmux_overlap_test",
    size = "medium",
    srcs = ["lhd_sim_hotmux_overlap_test.sh"],
    data = ["lhd_sim_hotmux_overlap.prp", "//lhd"],
    tags = ["cpu:2"],
)

sh_test(
    name = "lhd_sim_loop_carry_seed_test",
    size = "medium",  # an llvm and a slop simulator build side by side
    srcs = ["lhd_sim_loop_carry_seed_test.sh"],
    data = [
        "lhd_sim_loop_carry_seed.prp",
        "//lhd",
    ],
    tags = ["cpu:4"],
)

sh_test(
    name = "lhd_placement_memory_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_placement_memory_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# A native memory proxy beside a movable LEF BLOCK macro: the proxies are
# track-aligned against fixed geometry only, so both mappers place.
sh_test(
    name = "lhd_placement_memory_macro_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_placement_memory_macro_smoke.py"],
    data = [
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_liberty_memory_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_liberty_memory_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

# The declared ports of a memory: emitted ports, reports and the compile cache.
sh_test(
    name = "lhd_memory_ports_smoke",
    size = "small",
    srcs = ["lhd_memory_ports_smoke.py"],
    data = ["//lhd"],
)

sh_test(
    name = "lhd_tool_pipe_smoke",
    size = "small",
    srcs = ["lhd_tool_pipe_smoke.py"],
    data = ["//lhd"],
)

# The memory inventory of sources and of mapped netlists.
sh_test(
    name = "lhd_tool_memory_smoke",
    size = "small",
    srcs = ["lhd_tool_memory_smoke.py"],
    data = [
        "//lhd",
        "//tech/lhdfake2n:base",
    ],
)

# The register inventory, and what semdiff could not pair between two designs.
sh_test(
    name = "lhd_tool_state_diff_smoke",
    size = "small",
    srcs = ["lhd_tool_state_diff_smoke.py"],
    data = [
        "//lhd",
        "//tech/lhdfake2n:base",
    ],
)

sh_test(
    name = "lhd_synth_lint_smoke",
    size = "small",
    srcs = ["lhd_synth_lint_smoke.py"],
    data = [
        "abc_icg_q.lib",
        "//inou/prp:abc_tests",
        "//lhd",
    ],
)

sh_test(
    name = "sram_clock_gate",
    size = "small",
    srcs = ["sram_clock_gate.py"],
    data = [
        "abc_icg_q.lib",
        "sky130_fixture.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

py_test(
    name = "sram_pin_layout_smoke",
    size = "small",
    srcs = ["sram_pin_layout_smoke.py"],
    legacy_create_init = 0,
    data = ["//lhd", "//tech/lhdfake2n:base"],
)

py_test(
    name = "sram_path_timing_smoke",
    size = "small",
    srcs = ["sram_path_timing_smoke.py"],
    legacy_create_init = 0,
    data = [
        "//lhd",
        "//tech/lhdfake2n:base",
    ],
)

py_test(
    name = "wire_repeaters_smoke",
    size = "small",
    srcs = ["wire_repeaters_smoke.py"],
    legacy_create_init = 0,
    data = [
        "//lhd",
        "//tech/lhdfake2n:base",
    ],
)

sh_test(
    name = "lhd_synth_sram_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_synth_sram_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
    tags = ["pnr-full"],
)

sh_test(
    name = "lhd_macro_bringup_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_macro_bringup_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_remainder_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_remainder_smoke.py"],
    data = [
        "//inou/prp:abc_tests",
        "//lhd",
    ],
)

# synth.place.macro=h2d alone: the plain-flow controls it cannot combine with default off.
sh_test(
    name = "lhd_place_h2d_defaults_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_place_h2d_defaults_smoke.py"],
    data = [
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_placement_chunks_smoke",
    size = "small",
    srcs = ["lhd_placement_chunks_smoke.py"],
    data = ["//inou/lefdef:test_data", "//lhd", "//tools:synth_chunk_implementations"],
    tags = ["pnr-full"],
)

sh_test(
    name = "lhd_placement_macro_smoke",
    size = "small",
    timeout = "short",
    srcs = ["lhd_placement_macro_smoke.py"],
    shard_count = 4,
    data = [
        "//:scripts/macro_seed.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)

sh_test(
    name = "lhd_route_smoke",
    size = "small",
    srcs = ["lhd_route_smoke.py"],
    data = [
        "//lhd",
        "//inou/lefdef:test_data",
    ],
)

# Scalability contract (tools/regression.md): synthetic LNAST and LGraph inputs
# generated in C++ at 1x/4x/16x through every pass that must be linear.
# --config=all only.
cc_test(
    name = "scalability_test",
    size = "large",
    srcs = ["scalability_test.cpp"],
    shard_count = 2,  # Each independent pipeline keeps its full 1x/4x/16x sweep.
    copts = COPTS,
    # Timing ratios: run alone, not beside the rest of --config=all.
    tags = [
        "exclusive",
        "scalability",
    ],
    deps = [
        "//core",
        "//graph",
        "//inou/cgen:inou_cgen",
        "//lnast",
        "//pass/aegraph:pass_aegraph",
        "//pass/bitwidth:pass_bitwidth",
        "//pass/upass:pass_upass",
        "//upass/tolg:upass_tolg",
        "@googletest//:gtest_main",
        "@hhds//hhds:graph",
    ],
)

sh_test(
    name = "lhd_synth_released_output_smoke",
    size = "small",
    srcs = ["lhd_synth_released_output_smoke.py"],
    data = ["//tech/lhdfake2n:base", "//lhd"],
)

# lhd synth picks the x of a net with several writers (pass/synth/unknown_choice.cpp): the graph LEC proves the netlist
# against the source and the saved lg:, which keeps the x.
[sh_test(
    name = "lhd_unknown_choice_test" + suffix,
    size = "small",
    srcs = ["lhd_unknown_choice_test.sh"],
    data = _FLOW_DATA + [
        "unknown_choice.prp",
        "unknown_choice.sv",
        "//tech/lhdfake2n:base",
    ],
    env = {"MAPPER": mapper},
) for suffix, mapper in _MAPPERS]

# Writes to arrays at run-time indexes select each entry on its own (pass/synth/array_writes.cpp): the area of each module of
# array_write.sv, and the graph LEC and lgcheck on its netlist.
[sh_test(
    name = "lhd_array_write_test" + suffix,
    size = "small",
    srcs = ["lhd_array_write_test.sh"],
    data = _FLOW_DATA + [
        "array_write.sv",
        "//tech/lhdfake2n:base",
    ],
    env = {"MAPPER": mapper},
) for suffix, mapper in _MAPPERS]
