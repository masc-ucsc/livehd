# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "sh_test")
load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library")

load("//inou/slang:slang_ladder.bzl", "SLANG_LADDER")
load("//tools:copt_default.bzl", "COPTS")
load("//inou/prp:tests/equiv/fixtures.bzl", "LEGACY_YOSYS_PAIRS")

cc_library(
    name = "inou_slang",
    srcs = glob(
        ["*.cpp"],
        exclude = ["*test*.cpp"],
    ),
    hdrs = glob(["*.hpp"]),
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "@slang",  # Must be before pass because both have FMT and pass has priority (or slang fails)
    ] + [
        "//core",
        "//core:integer_limits",
        "//core:pyrope_ident",
        "//core:sim_program",
        "//pass/common:pass",
        "//pass/liberty:liberty_dff",
    ],
    alwayslink = True,  # Needed to have constructor called
)

cc_binary(
    name = "rewriter",
    srcs = ["tests/rewriter.cpp"],
    copts = COPTS,
    deps = [
        ":inou_slang",
    ],
)

cc_binary(
    name = "slang",
    srcs = ["tests/slang.cpp"],
    copts = COPTS,
    deps = [
        ":inou_slang",
    ],
)

# Verilog -> Pyrope emission must be byte-reproducible: the reader linearizes
# pointer-keyed sets, and a non-total sort key let generate-loop replicas
# permute, which RENAMES them through lname_of's `_sN` uniquing.
sh_test(
    name = "slang_emit_determinism",
    srcs = ["tests/slang_emit_determinism.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "slang_escaped_top",
    srcs = ["tests/escaped_top.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "slang_missing_source",
    srcs = ["tests/missing_source.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "slang_comb_initializer_silent",
    srcs = ["tests/comb_initializer_silent.sh"],
    data = ["//lhd"],
)

# Reader oracle (lhdsuite fpu): package `const` variables read as their initializer,
# a casez wider than 64 bits reads, a complete casez without default is not a latch.
# Checked by `lhd sim` against known outputs (LEC cannot see a reader bug).
sh_test(
    name = "slang_const_var_casez_oracle",
    srcs = ["tests/const_var_casez_oracle.sh"],
    data = ["//lhd"],
)

# Bit-pattern matches of case / casez / casex / inside / ==? / !=?, checked by
# `lhd sim` against known outputs (LEC cannot see a reader bug).
sh_test(
    name = "slang_case_patterns_oracle",
    srcs = ["tests/case_patterns_oracle.sh"],
    data = ["//lhd"],
)

# A DPI-C import call has no hardware body: outputs and return value read X (yosys-slang semantics).
sh_test(
    name = "slang_dpi_call_x",
    srcs = ["tests/dpi_call_x.sh"],
    data = ["//lhd"],
)

# A level-sensitive `always @(*)` of nonblocking assignments is combinational when
# every path assigns (Migen/LiteX output), a latch only when one path holds.
sh_test(
    name = "nonblocking_comb_latch_class",
    srcs = ["tests/nonblocking_comb_latch_class.sh"],
    data = [
        "tests/nonblocking_latch_class/partial_and_readback.v",
        "tests/sv/nonblocking_comb_always.v",
        "tests/sv/nonblocking_latch_kept.v",
        "//lhd",
    ],
    env = {
        "CLASS_FIXTURES": "inou/slang/tests/nonblocking_latch_class",
        "FIXTURES": "inou/slang/tests/sv",
    },
)

# Run-time severity tasks are not hardware: ignored with one warning per call.
sh_test(
    name = "severity_task_warning",
    srcs = ["tests/severity_task_warning.sh"],
    data = [
        "tests/sv/severity_tasks_ignored.sv",
        "//lhd",
    ],
    env = {"FIXTURES": "inou/slang/tests/sv"},
)

# `inout` is refused unless compile.slang.inout_as_driven lowers it by direction of use.
sh_test(
    name = "inout_as_driven",
    srcs = ["tests/inout_as_driven.sh"],
    data = ["//lhd"],
)

# Verilog high impedance and shared nets, against handwritten Pyrope models: `lhd lec` in both directions, wrong models it
# must refute, the saved ln: with verilog_origin cleared, and Icarus on every input under LHD_EXTERNAL_SIM=1. A new form
# is a module in tests/release/NAME.sv and its model in NAME_ref.prp. See tests/release/release.py.
_RELEASE_FIXTURES = [
    "buses",
    "children",
    "corners",
    "memories",
    "nets",
    "pads",
    "ports",
    "reads",
    "state",
    "values",
]

[sh_test(
    name = "slang_release_" + n,
    srcs = ["tests/release/release.py"],
    args = [
        "models",
        "$(location tests/release/%s.sv)" % n,
    ],
    data = [
        "tests/release/%s.sv" % n,
        "tests/release/%s_ref.prp" % n,
        "//lhd",
    ],
    tags = ["cpu:4"],
) for n in _RELEASE_FIXTURES]

# The source, its ln:, lg: and exported Pyrope are the same LEC reference, and the mapped netlist proves as well.
_RELEASE_FORMS = {
    "nets": [
        ("buses", "pair_ba"),
        ("nets", "pulled_types"),
        ("reads", "casez_bus"),
    ],
    "ports": [
        ("pads", "two_pads_and_writer"),
        ("ports", "child_and_assign"),
        ("state", "reg_reset"),
    ],
}

[sh_test(
    name = "slang_release_forms_" + name,
    srcs = ["tests/release/release.py"],
    args = ["forms"] + ["$(location tests/release/%s.sv):%s" % design for design in designs],
    data = [
        "//lhd",
        "//tech/lhdfake2n:base",
    ] + [
        "tests/release/%s%s" % (n, suffix)
        for n, _ in designs
        for suffix in (".sv", "_ref.prp")
    ],
    tags = ["cpu:4"],
) for name, designs in _RELEASE_FORMS.items()]

# Known outputs of shared nets under `lhd sim`.
sh_test(
    name = "slang_release_known",
    srcs = ["tests/release/release.py"],
    args = [
        "known",
        "$(location tests/release/known.sv)",
    ],
    data = [
        "tests/release/known.sv",
        "tests/release/known_tb.prp",
        "//lhd",
    ],
)

# The check of a cleared verilog_origin has to see a construct that needs the flag.
sh_test(
    name = "slang_release_flag_control",
    srcs = ["tests/release/release.py"],
    args = [
        "origin",
        "$(location tests/release/flag_control.sv)",
    ],
    data = [
        "tests/release/flag_control.sv",
        "//lhd",
    ],
)

# One file per refused form (`// :code:` and `// :message:`), and the warnings of writers that never release.
sh_test(
    name = "slang_release_rejects",
    srcs = ["tests/release/release.py"],
    args = ["rejects"] + ["$(location %s)" % src for src in glob(["tests/release/reject/*.sv"])],
    data = glob(["tests/release/reject/*.sv"]) + ["//lhd"],
)

sh_test(
    name = "automatic_packed_local",
    srcs = ["tests/automatic_packed_local.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "packed_struct_fullcase",
    srcs = ["tests/packed_struct_fullcase.sh"],
    data = ["//lhd"],
)

# `--reader slang -- -F filelist.f` passthrough: the verilog sources ride the
# raw slang driver args (a `-F` command file) with no positional `*.v` input.
sh_test(
    name = "slang_filelist",
    size = "large",
    srcs = ["tests/slang_filelist.sh"],
    data = glob(["tests/filelist/*"]) + ["//lhd"],
)

# Unpacked aggregate layout is checked against independent scalar RTL.
sh_test(
    name = "slang_unpacked_struct_layout",
    srcs = ["tests/unpacked_struct_layout.sh"],
    data = ["tests/sv/unpacked_struct_nested.sv", "tests/sv/unpacked_struct_oob.sv", "//lhd"],
)

# Behavioral RAMs retain Memory nodes through module instantiation.
sh_test(
    name = "slang_null_port_memory_structure",
    srcs = ["tests/null_port_memory.sh"],
    data = ["tests/sv/null_port_memory.v", "//lhd"],
)

# Unknown-module (blackbox) policy: without a user --ignore-unknown-modules
# the compile fails cleanly; with it, unknown instances become blackbox
# sub-instances the pyrope emission imports, and supplying their .prp
# definitions LEC-proves against the golden.
sh_test(
    name = "slang_blackbox",
    size = "large",
    srcs = ["tests/slang_blackbox.sh"],
    data = glob(["tests/blackbox/*"]) + ["//lhd"],
)

# The --reader slang coverage ladder: one slang_compile-*
# target per ladder entry (a tests/reader/*.v source not subsumed by a
# larger sibling), pinned to its strongest passing tier
# in slang_ladder.bzl (lec > verilog > lnast > error — see
# inou/slang/README.md). tests/slang_compile.sh enforces the expectation both
# ways, so a promotion or regression is an explicit ladder edit.
#
# Concurrency: inou.slang runs one isolated slang Driver/Compilation per file,
# sequentially. Parallelism comes from running independent bazel test actions
# concurrently — `bazel test //inou/slang:all` is the parallel sweep.

[sh_test(
    name = "slang_compile-%s" % t,
    size = "enormous" if t.startswith("long_") or t.startswith("nocheck_") else "large",
    srcs = ["tests/slang_compile.sh"],
    args = [
        SLANG_LADDER[t],
        "$(location tests/reader/%s.v)" % t,
    ],
    data = [
        "//inou/prp:tests/lec.py",
        "tests/reader/%s.v" % t,
        "//lhd",
    ],
    tags = [
        "slang_compile",
    ],
) for t in SLANG_LADDER.keys()]

# Paired sources live beside their Pyrope models; old names reuse the matrix.
[test_suite(
    name = "slang_compile-" + old,
    tests = ["//inou/prp:prp-equiv-" + pair],
) for old, pair in LEGACY_YOSYS_PAIRS.items()]


# Fully defined ready chains must not pass LEC by turning a forward read into X.
# One target runs the `lec_no_x` tier on every fixture in turn (a failure still
# prints FAIL(<top>) naming the fixture).
_READY_SIGNAL_FIXTURES = ["ready_signal_chain", "ready_signal_chain_1", "ready_signal_slices", "ready_signal_masked"]

sh_test(
    name = "slang_ready_signal_no_x",
    srcs = ["tests/slang_compile.sh"],
    args = ["lec_no_x"] + ["$(location //inou/prp:tests/equiv/%s.v)" % n for n in _READY_SIGNAL_FIXTURES],
    data = ["//inou/prp:tests/equiv/%s.v" % n for n in _READY_SIGNAL_FIXTURES] + [
        "//inou/prp:tests/lec.py",
        "//lhd",
    ],
    # `lec_no_x` runs a full LEC: reserve solver capacity like every other
    # formal-bearing slang case, and join the `slang_compile` sweep.
    tags = [
        "cpu:4",
        "slang_compile",
    ],
)

# Sets of fixtures that run as ONE target apiece through
# `slang_compile.sh auto f1 f2 ...`: the constant-clock warnings (`// :test:
# warning`: a clean compile, a `// :warning:` regex and the simplified Verilog,
# user ruling 2026-12-04), and the `// :test: error` rejects (each keeps its own
# `// :error:` regex): the derived-clock ones and the reader's other
# clean-rejection diagnostics.
_SV_CONST_CLOCK_WARNS = [
    "tests/sv/const_clock_%s_warn.v" % n
    for n in [
        "alias",
        "gate",
        "instance",
        "mem_instance",
        "mem_local",
        "mem_two_ports",
        "mem_unconnected",
        "missing",
        "unconnected_gated",
        "unconnected",
    ]
]

_SV_DERIVED_CLOCK_REJECTS = [
    "tests/sv/derived_clock_%s_reject.v" % n
    for n in [
        "and_data",
        "instance",
        "inverted",
        "mux",
        "or",
        "xor",
    ]
]

_SV_READER_REJECTS = [
    "tests/sv/bit_clock_blocking_reject.v",
    "tests/sv/bit_clock_dynamic_reject.v",
    "tests/sv/bit_clock_overlap_reject.v",
    "tests/sv/blocking_array_multiple_writers.sv",
    "tests/sv/deferred_for_runtime.v",
    "tests/sv/dual_async_set_reset_reject.v",
    "tests/sv/loop_continue.sv",
    "tests/sv/stream_partial.sv",
    "tests/sv/unbounded_while.sv",
    "tests/sv/while_counter_wrap.sv",
]

_SV_REJECT_SETS = {
    "slang_const_clock_warns": _SV_CONST_CLOCK_WARNS,
    "slang_derived_clock_rejects": _SV_DERIVED_CLOCK_REJECTS,
    "slang_reader_rejects": _SV_READER_REJECTS,
}

_SV_SOURCES = glob(
    [
        "tests/sv/*.v",
        "tests/sv/*.sv",
    ],
    allow_empty = True,
    exclude = [
        # These retain checks that a source/round-trip comparison cannot express.
        "tests/sv/scalar_initial_no_reset.v",
        "tests/sv/async_reset_memory.v",
        "tests/sv/mem_struct_slice_write.v",
        "tests/sv/ignored_assertion_past.sv",
        "tests/sv/packed_array_loop_reg_sroa.v",
        "tests/sv/*_tb.v",
        "tests/sv/*_helper.v",
        "tests/sv/*_helper.sv",
    ] + _SV_CONST_CLOCK_WARNS + _SV_DERIVED_CLOCK_REJECTS + _SV_READER_REJECTS,
)

# Fixtures with a `// :lec_solver: lgyosys` header: they shell out to lgcheck.
_SV_LGYOSYS = [
    "tests/sv/memory_sync_reset.v",
    "tests/sv/nb_dynamic_part_select_chain.v",
]

# A new ordinary SV regression is one source file: no per-case BUILD or script.
# Optional // :test: roundtrip|roundtrip_sim|error|warning|lec_no_x headers select shared
# checks (see tests/slang_compile.sh). A roundtrip_sim fixture carries its
# :verilog_re:/:verilog_not_re: structure checks and a sibling
# <stem>_tb.prp native testbench; an
# optional <stem>_tb.v event-level bench runs only with LHD_EXTERNAL_SIM=1.
[sh_test(
    name = "slang_%s" % src.split("/")[-1].rsplit(".", 1)[0],
    srcs = ["tests/slang_compile.sh"],
    args = [
        "auto",
        "$(location %s)" % src,
    ],
    data = [
        src,
        "//inou/prp:tests/lec.py",
        "//lhd",
    ] + glob(
        [
            src.rsplit(".", 1)[0] + "_tb.prp",
            src.rsplit(".", 1)[0] + "_tb.v",
        ],
        allow_empty = True,
    ) + (["//inou/yosys:scripts"] if src in _SV_LGYOSYS else []),
    # `lhd sim` finds the host C++ compiler (and LHD_EXTERNAL_SIM iverilog) on PATH.
    env_inherit = ["PATH"],
    # Keep bounded formal checks from oversubscribing frontend/solver capacity.
    tags = ["cpu:4"],
) for src in _SV_SOURCES]

[sh_test(
    name = name,
    srcs = ["tests/slang_compile.sh"],
    args = ["auto"] + ["$(location %s)" % src for src in srcs],
    data = srcs + [
        "//inou/prp:tests/lec.py",
        "//lhd",
    ],
    env_inherit = ["PATH"],
    tags = ["cpu:4"],
) for name, srcs in _SV_REJECT_SETS.items()]

sh_test(
    name = "slang_scalar_initial_no_reset",
    size = "large",
    srcs = ["tests/scalar_initial_no_reset_test.sh"],
    data = [
        "tests/sv/scalar_initial_no_reset.v",
        "//inou/prp:tests/lec.py",
        "//inou/yosys:scripts",
        "//lhd",
    ],
)

# An asynchronous reset rung that resets every memory entry to a constant is
# the memory's asynchronous reset, not a demoted synchronous one: Pyrope,
# Verilog and certificate spellings, LEC, the forms that still demote, the
# initial-contents rule, and an event-level leg under LHD_EXTERNAL_SIM=1.
sh_test(
    name = "slang_async_reset_memory",
    srcs = ["tests/async_reset_memory_test.sh"],
    data = [
        "tests/sv/async_reset_memory.v",
        "//lhd",
        "//tech:cgen_memory_rtl",
    ],
    # The optional event-level leg finds iverilog/vvp on PATH.
    env_inherit = ["PATH"],
)

# The reader's lowering of an asynchronous memory reset is the hand-written
# Pyrope of the same memory. Per form (an input, active high, a bit select, a
# derived reset, an element list, nested loops): the memory declaration, the
# certificate's memory records, flops and outputs, and the LEC verdict of each
# side against its own emitted Verilog agree.
sh_test(
    name = "slang_async_reset_memory_align",
    srcs = ["tests/async_reset_memory_align_test.sh"],
    data = glob(["tests/async_reset_memory_align/*"]) + [
        "tests/async_reset_memory_align.py",
        "//lhd",
        "//tech:cgen_memory_rtl",
    ],
    # python3 for the declaration and certificate comparisons.
    env_inherit = ["PATH"],
    tags = ["cpu:4"],
)

# `initial-ignored` fires only for what the initial-block harvest dropped, and
# names it: fully harvested blocks are silent.
sh_test(
    name = "slang_initial_ignored",
    srcs = ["tests/initial_ignored_test.sh"],
    data = ["//lhd"],
)

# A variable whose entries or bits have several kinds of driver (combinational,
# clocks, latches) equals one variable per entry; the old reading is refuted.
sh_test(
    name = "slang_mixed_drivers",
    srcs = ["tests/mixed_drivers_test.sh"],
    data = [
        "//lhd",
        "//tech:cgen_memory_rtl",
    ],
    tags = [
        "cpu:8",
        "no-sandbox",  # invokes the in-process cvc5 engines
    ],
)

# Counters, iteration locals and stored state of a loop, unrolled and rolled,
# equal a design without the loop.
sh_test(
    name = "slang_loop_state",
    srcs = ["tests/loop_state_test.sh"],
    data = [
        "//lhd",
        "//tech:cgen_memory_rtl",
    ],
    tags = [
        "cpu:8",
        "no-sandbox",  # invokes the in-process cvc5 engines
    ],
)

# Contents given to a whole array (declaration initializers, `initial m = '{…}`)
# equal the same contents written entry by entry; a wrong entry is refuted.
sh_test(
    name = "slang_array_initializer",
    srcs = ["tests/array_initializer_test.sh"],
    data = [
        "//lhd",
        "//tech:cgen_memory_rtl",
    ],
    env_inherit = ["PATH"],  # python3 writes the designs
    tags = [
        "cpu:8",
        "no-sandbox",  # invokes the in-process cvc5 engines
    ],
)

sh_test(
    name = "slang_ignored_assertion_past",
    srcs = ["tests/ignored_assertion_past_test.sh"],
    data = [
        "tests/sv/ignored_assertion_past.sv",
        "//lhd",
    ],
)

sh_test(
    name = "slang_deep_fold_chain",
    srcs = ["tests/deep_fold_chain_test.sh"],
    data = [
        "//lhd",
    ],
)

sh_test(
    name = "slang_packed_array_loop_reg_sroa",
    size = "large",
    srcs = ["tests/packed_array_loop_reg_sroa_test.sh"],
    args = ["$(location tests/sv/packed_array_loop_reg_sroa.v)"],
    data = [
        "tests/sv/packed_array_loop_reg_sroa.v",
        "//lhd",
    ],
)

sh_test(
    name = "slang_mem_struct_slice_write",
    size = "large",
    srcs = ["tests/mem_struct_slice_write_test.sh"],
    data = [
        "tests/sv/mem_struct_slice_write.v",
        "//lhd",
    ],
)

sh_test(
    name = "slang_memory_clock_diagnostic",
    size = "large",
    srcs = ["tests/memory_clock_diagnostic.sh"],
    data = [
        "//lhd",
        "//tools:native_sim.py",
        "//tech:cgen_memory_rtl",
    ],
    # `lhd sim` finds the host C++ compiler (and LHD_EXTERNAL_SIM iverilog) on PATH.
    env_inherit = ["PATH"],
)

test_suite(
    name = "integration",
    tests = [":slang_" + src.split("/")[-1].rsplit(".", 1)[0] for src in _SV_SOURCES] + [":" + name for name in _SV_REJECT_SETS],
)

# Vendor-bundle compatibility labels: `compile.slang.translate_off` (default true) and
# `compile.slang.ignore_uninstantiated_modules` (NVDLA's generated vmod tree).
sh_test(
    name = "slang_vendor_bundle_options",
    size = "small",
    timeout = "short",
    srcs = ["tests/vendor_bundle_options.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "slang_function_in_nonblocking_index",
    size = "small",
    timeout = "short",
    srcs = ["tests/function_in_nonblocking_index.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "slang_reachable_modules",
    size = "small",
    timeout = "short",
    srcs = ["tests/reachable_modules.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "slang_routing_protection",
    size = "small",
    timeout = "short",
    srcs = ["tests/routing_protection.sh"],
    data = ["//lhd"],
)

sh_test(
    name = "slang_passive_interfaces",
    srcs = ["tests/passive_interfaces.sh"],
    data = [
        "tests/interfaces/passive.sv",
        "tests/interfaces/unsupported.sv",
        "//lhd",
        "//inou/yosys:yosys2",
    ],
)

# HDL-only parser fixtures live here; behavioral HDL/Pyrope pairs live in inou/prp.
exports_files(glob(["tests/reader/*.v"]))
