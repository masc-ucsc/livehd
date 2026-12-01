# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test", "sh_test")
load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library")

load("//tools:copt_default.bzl", "COPTS")
load("//inou/prp:tests/equiv/fixtures.bzl", "hdl_sources")

_EQUIV_HDL = hdl_sources()

exports_files(["tests/yvr_test.py"], visibility = ["//inou/yosys:__pkg__"])

exports_files([
    "tests/equiv/loop_lru_bit_update.prp",
    "tests/equiv/ready_signal_chain.v",
    "tests/equiv/ready_signal_chain_1.v",
    "tests/equiv/ready_signal_slices.v",
    "tests/equiv/ready_signal_masked.v",
    "tests/lec.py",
    "tests/pyrope/proc_lambda.prp",
    "tests/pyrope/simple.prp",
    "tests/comptime/trivial_if.prp",
    "tests/sim/chained_clock_gates.prp",
    "tests/sim/cond_acc_inflight.prp",  # 3f-fluid TG: //pass/lnast_llvm:token_region_test
    "tests/sim/fbuf_random_retry.prp",
    "tests/sim/fluid_pipe_gated.prp",
    "tests/sim/stage_payload_enable.prp",
    "tests/sim/flop_feeds_transparent_high_latch.prp",
    "tests/sim/flop_sim_negedge_sole_clock.prp",
    "tests/sim/mem_color_direct.prp",
    "tests/sim/mem_whole.prp",
    "tests/sim/mem_none_color_random.prp",
    "tests/sim/packed_update_chain.prp",
    "tests/sim/cond_call_always_consumer.prp",
    "tests/sim/color_kernel_multiwrite.prp",
    "tests/sim/color_kernel_unsigned_msb.prp",
    "tests/sim/color_kernel_llvm_scalar.prp",
    "tests/sim/color_kernel_llvm_reg.prp",
    "tests/sim/ordered_state.prp",
    "tests/sim/color_small_comb.prp",
    "tests/sim/color_kernel_llvm_reg_const.prp",
    "tests/sim/color_kernel_llvm_wide.prp",
    "tests/sim/reduce_wide.prp",
    "tests/sim/color_kernel_llvm_mem_whole.prp",
    "tests/sim/mem_sim_gated_clock.prp",
    "tests/sim/loop_roll_conditional_state_call.prp",
    "tests/sim/loop_state_multi_carry.prp",
    "tests/sim/loop_mixed_carry.prp",
    "tests/sim/loop_inline_colors.prp",
    "tests/sim/div_narrow_result.prp",
    "tests/sim/llvm_native_division.prp",
    "tests/sim/llvm_boundary_slices.prp",
    "tests/sim/loop_inlined_capture.prp",
    "tests/sim/loop_inlined_array.prp",
    "tests/sim/mem_wensize_lanes.prp",
    "tests/sim/loop_fused_state.prp",
    "tests/sim/loop_carry_kinds_sim.prp",
    "tests/sim/loop_roll_carry.prp",
    "tests/sim/loop_hierarchy.prp",
    "tests/sim/loop_invariant_broadcast.prp",
    "tests/sim/tune_idle_tables.prp",
    "tests/sim/tune_lfsr.prp",
    "tests/sim/loop_carry_split_reset_domains.prp",
    "tests/sim/kernel_lane_split_negedge_rf.prp",
    "tests/sim/icg_secondary_clock_dirty.prp",
])

# The pyrope/verilog golden pairs (used by the lhd flow-matrix tests).
filegroup(
    name = "equiv_tests",
    srcs = glob(["tests/equiv/*"]),
    visibility = ["//visibility:public"],
)

# Hierarchical Pyrope fixtures shared by the color / partition / abc pass tests
# (a combinational and a sequential multi-level design).
filegroup(
    name = "hier_tests",
    srcs = [
        "tests/pyrope/hier_comb.prp",
        "tests/pyrope/hier_seq.prp",
    ],
    visibility = ["//visibility:public"],
)

# pass.abc fixtures (task 2a-abc): a flat combinational Pyrope design plus a
# small self-contained Liberty so the ABC tech-map + LEC test is hermetic (no
# PDK dependency).
filegroup(
    name = "abc_tests",
    srcs = [
        "tests/abc/clock_gate_latch.v",  # lhd_unate_smoke pins its full-design proof
        "tests/abc/test.lib",
        "tests/abc/test_qn.lib",
        "tests/abc/timing.lib",
        "tests/pyrope/abc_arith.prp",
        "tests/pyrope/abc_block_attr.prp",
        "tests/pyrope/abc_boundary.prp",
        "tests/pyrope/abc_comb.prp",
        "tests/pyrope/abc_comb_loop.prp",
        "tests/pyrope/abc_constmul.prp",
        "tests/pyrope/abc_flat_names.prp",
        "tests/pyrope/abc_mathops.prp",
        "tests/pyrope/abc_mem.prp",
        "tests/pyrope/abc_pi_fanout.prp",
        "tests/pyrope/abc_seq.prp",
        "tests/pyrope/abc_ware_attr.prp",
        "tests/pyrope/hier_seq.prp",
    ],
    visibility = ["//visibility:public"],
)

# `lhd pyrope style`: source-only Tree-sitter analysis (repetition, tuple/bundle
# copies, single-destination conditionals, hand-written resets). Independent of
# the compiler front end; the CLI presents its Report and tests/style/ pins each
# rule with a small fixture (`prp-style-<name>` targets).
cc_library(
    name = "pyrope_style",
    srcs = ["pyrope_style.cpp"],
    hdrs = ["pyrope_style.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "@tree_sitter",
        # Provides tree_sitter_pyrope().
        "@tree_sitter_pyrope//:prpfmt",
    ],
)

# The run-time ABI of the LLVM testbench flow, header-only: shared by tb_llvm.cpp (generator) and the standalone
# `lhd_simrt` runtime, which must not link the compiler.
cc_library(
    name = "tb_abi",
    hdrs = ["tb_abi.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "tb_integer",
    hdrs = ["tb_integer.hpp"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = ["//core:sim_values", "@llvm-project//llvm:Support"],
)

cc_library(
    name = "inou_prp",
    srcs = glob(
        ["*.cpp"],
        exclude = [
            "*test*.cpp",
            # Own library (tree-sitter only, no LiveHD deps): see :pyrope_style.
            "pyrope_style.cpp",
            # Standalone gtest smoke check (no _test suffix: it exercises only
            # the external prpparse API, not a sibling .cpp here).
            "prpparse_stream_smoke.cpp",
        ],
    ),
    hdrs = glob(
        ["*.hpp"],
        exclude = ["pyrope_style.hpp"],
    ),
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        "//core",
        ":tb_integer",
        "//core:serialization_hdrs",
        "//core:sim_values",
        "//inou/cgen:sim_llvm_target",
        "//lnast",
        "//pass/common:pass",
        # THE attribute-name vocabulary (battr.hpp). Header-only, so this does
        # NOT link the upass/core plugin -- it just stops prp2lnast from
        # hand-copying the list, which had already drifted both ways.
        "//upass/core:battr_hdr",
        # The integer-type width ceiling (kMaxIntTypeWidth). Header-only for the
        # same reason as battr_hdr: one ceiling, no hand-copied constant that can
        # drift from the one the uPass generic binder enforces.
        "//upass/core:range_bits_hdr",
        "@prpparse",
        # 2f-sim B0: prp_sim reads cgen_sim's per-module <stem>.iface.json
        # manifest instead of text-scraping the generated headers.
        "@rapidjson",
        # tb_llvm: the testbench is lowered straight to an LLVM object (no generated C++).
        "@llvm-project//llvm:BitWriter",
        "@llvm-project//llvm:CodeGen",
        "@llvm-project//llvm:Core",
        "@llvm-project//llvm:MC",
        "@llvm-project//llvm:Passes",
        "@llvm-project//llvm:Support",
        "@llvm-project//llvm:Target",
        "@llvm-project//llvm:TargetParser",
    ] + select({
        "@platforms//cpu:aarch64": [
            "@llvm-project//llvm:AArch64AsmParser",
            "@llvm-project//llvm:AArch64CodeGen",
        ],
        "@platforms//cpu:x86_64": [
            "@llvm-project//llvm:X86AsmParser",
            "@llvm-project//llvm:X86CodeGen",
        ],
        "//conditions:default": [
            "@llvm-project//llvm:AllTargetsAsmParsers",
            "@llvm-project//llvm:AllTargetsCodeGens",
        ],
    }),
    alwayslink = True,
)

# 2f-stream: the streaming seam keeps the CST arena bounded to one construct.
# Standalone smoke check of the external prpparse streaming API (no sibling
# prpparse_stream.cpp here, so no _test suffix).
cc_test(
    name = "prpparse_stream_smoke",
    srcs = ["prpparse_stream_smoke.cpp"],
    copts = COPTS,
    deps = [
        "@googletest//:gtest_main",
        "@prpparse",
    ],
)

# Error fixtures that are adjacent edges of ONE diagnostic site (a row of the same
# table, a branch of the same lexer/parser function) share a single target
# `prp-errors-<group>` instead of one `prp-<stem>` each: the harness takes a
# repeated `-i`, runs every listed fixture in order, prints each fixture's own
# `<name>.prp - error - success/FAILED` line, and fails if any of them does. The
# fixtures stay ordinary `tests/errors/*.prp` files with their own
# `:error:`/`:help:`/`locate_error_here` checks; they are only excluded from the
# per-file glob below. To add a fixture to a group, list its stem here; run one by
# hand with `tests/pyrope_test.py -i inou/prp/tests/errors/<stem>.prp`.
_ERR_MERGED = {
    # 3f-fluid CL2 review: array lane types, array don't-care inits, unsized generic binds.
    "cl2-array-elem": [
        "array_init_bool_partial_dontcare",
        "array_init_unsigned_neg_dontcare",
        "array_lane_port_bool_const_eq",
        "array_lane_port_bool_rt_arith",
        "array_lane_port_u1_const_cond",
        "array_lane_reg_bool_const_arith",
        "generic_unsized_bind_mod_port",
    ],
    # Rows of the `mistakes[]` table in prp2lnast.cpp (not a Pyrope attribute name).
    "attribute-names": [
        "attribute_bit_singular",
        "attribute_clk_renamed",
        "attribute_file_removed",
        "attribute_init_read_renamed",
        "attribute_init_renamed",
        "attribute_loc_removed",
        "attribute_saturate_removed",
        "attribute_width_renamed",
    ],
    # Lexer::escape_end/bad_escape and Parser::check_format_spec edges.
    "string-lexer": [
        "spec_lexical_str_escape_u_digits",
        "spec_lexical_str_escape_u_empty",
        "spec_lexical_str_escape_u_nobrace",
        "spec_lexical_str_escape_u_range",
        "spec_lexical_str_escape_x_digits",
        "spec_lexical_str_escape_lbrace",
        "spec_lexical_str_escape_unknown",
        "spec_lexical_ident_escape_unknown",
        "spec_lexical_str_spec_backslash",
        "spec_lexical_str_spec_brace",
        "spec_lexical_str_spec_empty",
        "spec_lexical_str_spec_no_expr",
    ],
    # One call site per role of prpparse error_type_word_name.
    "typeword-names": [
        "typeword_reserved_name",
        "typeword_reserved_port",
        "spec_types_reserved_field_read_dot",
        "spec_types_reserved_field_decl",
        "spec_types_reserved_lambda_name",
        "spec_types_reserved_type_alias",
        "spec_types_reserved_enum_member",
        "spec_types_reserved_loop_var",
        "spec_types_reserved_named_arg",
    ],
    # prpparse require_plain_name / error_reserved_name: one per binding site and
    # per keyword-table row.
    "reserved-word-names": [
        "spec_syntax_reserved_step",
        "spec_syntax_reserved_tick",
        "spec_syntax_tick_step_dot_field",
        "spec_syntax_tick_step_lambda_name",
        "spec_syntax_tick_step_tuple_field",
        "uniform_name_argument",
        "uniform_name_attribute",
        "uniform_name_enum",
        "uniform_name_generic_bind",
        "keyword_as_identifier",
        "nil_as_name",
    ],
    # 3f-fluid subtask A: one fixture per rejected `x.[valid] = c` target (tolg
    # lower_valid_write, prp2lnast check_writes_in_scope).
    # 3f-fluid subtask C: the compile-time invalid-read check (upass.tolg
    # finalize_valid_checks): a commit point that is provably never valid.
    "invalid-read": [
        "invalid_into_reset_reg",
        "invalid_into_reset_reg_path",
        "invalid_output_never_valid",
        # 3f-fluid VP: a provably invalid output stays the compile error with
        # its valid crossing the port, also beside a dead caller.
        "invalid_read_dead_caller",
    ],
    # Owner ruling R-C (prp2lnast report_reg_needs_init): a `reg` with no
    # initializer, one fixture per shape of the hint's spellings.
    "reg-needs-init": [
        "reg_needs_init",
        "reg_needs_init_attrs",
        "reg_needs_init_clear",
        "reg_needs_init_empty_attr",
        "reg_needs_init_initial",
        "reg_needs_init_output",
        "reg_needs_init_tuple",
    ],
    "valid-write": [
        "valid_write_const",
        "valid_write_output",
        "valid_write_raw_dontcare",
        "valid_write_raw_reg",
        "valid_write_reset_reg",
        "valid_write_undeclared",
    ],
    # 3f-fluid subtask D: the binding rules of the `Clear` type -- a comb declares
    # none, two leave no implicit clear, a Clock never binds one (minted or
    # declared), and the minted `clear` input never clashes with a port or a
    # variable of that name (upass.tolg setup_io_impl / check_clock_reset_bind /
    # clear_sig, prp2lnast comb-clock-reset-input).
    "clear-bind": [
        "clear_ambiguous",
        "clear_bind_clock",
        "clear_bind_clock_declared",
        "clear_comb_input",
        "clear_mint_collision",
        "clear_var_collision",
    ],
    # 3f-fluid subtask D: per-state `clear_pin=` rules -- a name (never an
    # expression), the only constant is the opt-out `false`, state with no reset
    # value (register or memory) has nothing to clear, and an async memory can
    # not take the synchronous clear.
    "clear-pin": [
        "clear_async_memory",
        "clear_pin_constant",
        "clear_pin_constant_folded",
        "clear_pin_expression",
        "clear_pin_no_reset",
        "clear_pin_no_reset_memory",
    ],
    # 3f-fluid E: Prp2lnast::process_try_statement, reached outside a fluid
    # lambda as a plain statement, as the last item of a code block, and inside
    # a comb's single if (desugar_fluid expands every try of a fluid body).
    "try-outside-fluid": [
        "try_block_value_outside_fluid",
        "try_in_if_outside_fluid",
        "try_outside_fluid",
    ],
    # 3f-fluid subtask K: Prp2lnast::reject_fluid for what still has no
    # lowering: a fluid lambda TYPE and a `fluid stage` in a `pipe` or a
    # `comb` (F lowers it inside a fluid body, FM in a mod or a raw block).
    "fluid-not-implemented": [
        "fluid_lambda_type_field_not_implemented",
        "fluid_lambda_type_param_not_implemented",
        "fluid_lambda_type_return_not_implemented",
        "fluid_stage_not_implemented",
        "fluid_type_alias_not_implemented",
    ],
    # 3f-fluid E: who may call a fluid (upass.tolg lower_func_call: comb and pipe
    # may not) and the generated handshake port names (prp2lnast).
    "fluid-calls": [
        "fluid_anonymous",
        "fluid_call_arg_named",
        "fluid_call_arg_named_fluid",
        "fluid_call_from_comb",
        "fluid_call_from_pipe",
        "fluid_call_unbound",
        "fluid_call_unbound_mod",
        "fluid_multi_output",
        "fluid_pipe_call",
        "fluid_port_collision",
        "fluid_retry_twice",
        "fluid_token_shared_mod",
    ],
    # 3f-fluid E: the other rules of a fluid body and of a fluid call
    # (prp2lnast_fluid.cpp, upass.tolg).
    "fluid-rules": [
        "fluid_attr_not_fluid",
        "fluid_call_arg",
        "fluid_call_arg_plain",
        "fluid_call_conditional",
        "fluid_calls_mod",
        "fluid_decl_not_call",
        "fluid_handshake_field",
        "fluid_handshake_self",
        "fluid_handshake_write",
        "fluid_input_write",
        "fluid_mut_in_fluid",
        "fluid_output_timing",
        "fluid_plain_stage",
        "fluid_port_modifier",
        "fluid_token_shared",
        "fluid_try_mem_read",
        "fluid_try_output",
        "fluid_try_reg",
        "fluid_try_rewrite",
        "fluid_valid_override_else",
    ],
    # 3f-fluid F: fluid stages (prp2lnast_fluid.cpp): a value crosses a stage
    # only through a fluid stage, a token has one consumer stage, and a fluid
    # stage is one top-level name with a literal depth.
    "fluid-stage": [
        "fluid_stage_attr",
        "fluid_stage_conditional",
        "fluid_stage_count",
        "fluid_stage_cross",
        "fluid_stage_cycle",
        "fluid_stage_deep",
        "fluid_stage_lvalue",
        "fluid_stage_mod_arg",
        "fluid_stage_mod_conditional",
        "fluid_stage_mod_untyped",
        "fluid_stage_mod_wider",
        "fluid_stage_split",
        "fluid_stage_tuple",
        "fluid_stage_tuple_local",
        "fluid_stage_value",
        "fluid_stage_write",
    ],
    # 3f-fluid G (R7): a pipe inside a fluid body (prp2lnast_fluid.cpp
    # pipe_stage/check_pipe_drop, upass.tolg check_fluid_pipe_calls): a token
    # the arrival stage provably leaves unread, a held pipe result, and the
    # stage count of a pipe call.
    "fluid-pipe": [
        "fluid_pipe_cast",
        "fluid_pipe_clock_pin",
        "fluid_pipe_comb",
        "fluid_pipe_drop",
        "fluid_pipe_drop_input",
        "fluid_pipe_latency",
        "fluid_pipe_latency_generic",
        "fluid_pipe_retry",
        "fluid_pipe_tuple_lvalue",
        "fluid_pipe_unread",
    ],
    # 3f-fluid P: a generic pipe depth or stage count is held to the rules of a
    # literal one (upass.runner maybe_specialize_template_call), and a pipe
    # called with its default bind keeps its depth (timecheck).
    "generic-depth": [
        "pipe_depth_generic_mismatch",
        "pipe_depth_generic_zero",
        "stage_count_generic_zero",
    ],
    # 3f-fluid G cleanup: a handshake read is a Bool (docs 04-variables).
    "handshake-bool": [
        "valid_read_int_assign",
        "valid_read_int_bind",
        "valid_read_int_op",
    ],
    # 3f-fluid L: raw fluid blocks (`fluidcheck=false`, decision Q11): the
    # attribute's own rules (prp2lnast), what a raw body may not do
    # (prp2lnast_fluid.cpp), and the invalid-read check it keeps (upass.tolg).
    "fluid-raw": [
        "fluid_raw_handshake_field",
        "fluid_raw_handshake_write",
        "fluid_raw_input_write",
        "fluid_raw_invalid_read",
        "fluid_raw_retry_read_order",
        "fluid_raw_try",
        "fluidcheck_bad_value",
        "fluidcheck_not_fluid",
    ],
}

[
    sh_test(
        name = "prp-%s" % prp_file.split("/")[-1].split(".")[0],
        srcs = ["tests/pyrope_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:%s)" % prp_file,
        ],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/prplib.py",
            "//inou/prp:tests/pyrope_test.py",
            "//inou/prp:%s" % prp_file,
            "//lhd",
        ],
    )
    for prp_file in glob(
        [
            "tests/pyrope/*.prp",
            "tests/comptime/*.prp",
            "tests/verification/*.prp",
            "tests/errors/*.prp",
        ],
        exclude = ["tests/errors/%s.prp" % n for names in _ERR_MERGED.values() for n in names] +
                  # Compiled (stricter, plus a Verilog check) by prp-memory-multiclock-verilog.
                  ["tests/pyrope/memory_multiclock_ports.prp"],
    )
]

[
    sh_test(
        name = "prp-errors-%s" % group,
        srcs = ["tests/pyrope_test.py"],
        args = [x for n in names for x in ["-i", "$(location //inou/prp:tests/errors/%s.prp)" % n]],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/prplib.py",
            "//inou/prp:tests/pyrope_test.py",
            "//lhd",
        ] + ["//inou/prp:tests/errors/%s.prp" % n for n in names],
    )
    for group, names in _ERR_MERGED.items()
]

# 3f-fluid "Done when": every example of the fluid chapter (docs 06d) and the
# fluid parts of 06b/06c/04-variables/04b/07 elaborates, and an example marked
# as an error gives its error. Each tests/doc/doc_fluid_*.prp holds one snippet
# verbatim between marker lines, plus only the declarations it names; one
# target runs them all (repeated `-i`). Keep a fixture in step with its snippet
# when the docs change.
sh_test(
    name = "prp-doc-fluid",
    srcs = ["tests/pyrope_test.py"],
    args = [x for f in sorted(glob(["tests/doc/doc_fluid_*.prp"])) for x in ["-i", "$(location //inou/prp:%s)" % f]],
    data = [
        "//inou/prp:tests/lec.py",
        "//inou/prp:tests/prplib.py",
        "//inou/prp:tests/pyrope_test.py",
        "//lhd",
    ] + ["//inou/prp:%s" % f for f in glob(["tests/doc/doc_fluid_*.prp"])],
)

# Pyrope rejects a statically out-of-range array index in uPass. A dynamic
# index cannot be decided until execution, so the emitted Verilog keeps a bounds
# assertion on the index; native simulation checks the in-range values. The
# native simulator does not evaluate lgassert yet, so the diagnostic FIRING is
# checked only by the event-simulator leg: --test_env=LHD_EXTERNAL_SIM=1 plus a
# --test_env=PATH=... that reaches iverilog/vvp (add --strategy=TestRunner=local
# when they live under /tmp, which the sandbox hides). Missing tools then FAIL.
sh_test(
    name = "prp-array-oob-runtime",
    srcs = ["tests/array_oob_runtime_test.sh"],
    args = ["$(location //inou/prp:tests/lgraph/array_oob_runtime.prp)"],
    data = [
        "//inou/prp:tests/lgraph/array_oob_runtime.prp",
        "//tools:native_sim.py",
        "//lhd",
    ],
)

# `x == K` guarding the address `x - c` (circular-buffer previous slot) narrows
# the else arm in pass.bitwidth; a guard on a different value must not.
sh_test(
    name = "prp-mem-addr-eq-guard",
    srcs = ["tests/mem_addr_eq_guard_test.sh"],
    args = [
        "$(location //inou/prp:tests/lgraph/mem_addr_eq_guard.prp)",
        "$(location //inou/prp:tests/lgraph/mem_addr_eq_guard_bad.prp)",
    ],
    data = [
        "//inou/prp:tests/lgraph/mem_addr_eq_guard.prp",
        "//inou/prp:tests/lgraph/mem_addr_eq_guard_bad.prp",
        "//lhd",
    ],
)

# A runtime bit-range write whose endpoints arrive REVERSED (upper endpoint
# `i-1` can even go negative). Two obligations, neither statically decidable:
# the destination comes back untouched (native simulation), and the
# descending-range diagnostic fires (a signed guard on both endpoints is
# checked statically; firing only under LHD_EXTERNAL_SIM, as above).
sh_test(
    name = "prp-range-reversed-runtime",
    srcs = ["tests/range_reversed_runtime_test.sh"],
    args = ["$(location //inou/prp:tests/lgraph/range_reversed_runtime.prp)"],
    data = [
        "//inou/prp:tests/lgraph/range_reversed_runtime.prp",
        "//tools:native_sim.py",
        "//lhd",
    ],
)

# Nested block comments / `x` == x where the fixture runner cannot look: the
# incremental cache fingerprint, the parser-depth guard, and canonical
# test/formal block names and selectors (no C++ build: --list-tests only).
sh_test(
    name = "prp-comment-backtick-smoke",
    srcs = ["tests/comment_backtick_smoke.sh"],
    data = ["//lhd"],
)

# Fast R5 regression: the fixture is excluded from the ordinary pyrope glob
# above, so this target covers both halves: the default pipeline must accept the
# clock tuple (the pre-fix tolg failure), and the emitted Verilog must not have
# collapsed it to one shared clock.
sh_test(
    name = "prp-memory-multiclock-verilog",
    srcs = ["tests/memory_multiclock_test.py"],
    args = [
        "-i",
        "$(location //inou/prp:tests/pyrope/memory_multiclock_ports.prp)",
    ],
    data = [
        "//inou/prp:tests/memory_multiclock_test.py",
        "//inou/prp:tests/pyrope/memory_multiclock_ports.prp",
        "//lhd",
    ],
)

# Expected-warning tests (`:type: warning`, in tests/warnings/): the program
# must COMPILE CLEANLY but emit a warning diagnostic whose message/hint match
# the header :warning:/:help: regexes (the lint counterpart of tests/errors/).
# A `locate_warning_here` comment pins the warning's line. Distinct `prp-warn-`
# prefix so the target names cannot collide with the `prp-` glob above.
[
    sh_test(
        name = "prp-warn-%s" % prp_file.split("/")[-1].split(".")[0],
        srcs = ["tests/pyrope_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:%s)" % prp_file,
        ],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/prplib.py",
            "//inou/prp:tests/pyrope_test.py",
            "//inou/prp:%s" % prp_file,
            "//lhd",
        ],
    )
    for prp_file in glob(["tests/warnings/*.prp"])
]

# Style-hint tests (`:type: style`, in tests/style/): `lhd pyrope style` must
# report exactly the rule codes in the header `:style:` (or `none` for a clean
# file), each hint naming its `// prp-style-allow <code>` tag. One small fixture
# per rule plus negatives and the allow-scope cases; without them a regression in
# the analyzer would pass silently. Distinct `prp-style-` target prefix.
[
    sh_test(
        name = "prp-style-%s" % prp_file.split("/")[-1].split(".")[0],
        srcs = ["tests/pyrope_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:%s)" % prp_file,
        ],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/prplib.py",
            "//inou/prp:tests/pyrope_test.py",
            "//inou/prp:%s" % prp_file,
            "//lhd",
        ],
    )
    for prp_file in glob(["tests/style/*.prp"])
]

# TBD-feature trackers (tests/fixme/): NONE at the moment (2026-10-05). A
# documented-but-unimplemented feature, or a known BUG on valid code, is added
# here as a `.prp` under tests/fixme/ plus a `prp-tbd-<name>` sh_test over it
# tagged `fixme` (`.bazelrc` filters `-fixme`, so `bazel test //...` stays green;
# run one with `--test_tag_filters=`). The last two occupants left the list:
# stdlib_import (the `import("prp")` wish-list chapter) was deleted, and
# vector_io_ports was split into tests/errors/vector_io_ports_bare_type.prp (`v:(U4, U8)` is
# a compile error), tests/pyrope/vector_io_ports.prp and tests/sim/
# vector_io_ports_runtime.prp (the legal positional spellings `v:(_:U4, _:U8)`
# and `v:[]`). mixed_defaulted_tuple_type went to tests/sim/ (2026-10-04).

# Import tests (2f-lnimport): multi-file — an importer plus the unit(s) it
# imports. Each test names its inputs via the `:files:` header; every .prp in
# tests/imports/ is bundled into data so the header's repo-relative paths
# resolve at runtime. A `lib_*.prp` is an imported dependency only (no
# standalone target — it is meaningful only as another unit's import). A
# `:ln_files:` header compiles those units into an `ln:` dir first and hands the
# fixture that dir instead (the two-invocation flow: a concrete mod/pipe comes
# back pre-elaborated), see prplib.py prebuild_ln_files.
[
    sh_test(
        name = "prp-import-%s" % prp_file.split("/")[-1].split(".")[0],
        srcs = ["tests/pyrope_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:%s)" % prp_file,
        ],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/prplib.py",
            "//inou/prp:tests/pyrope_test.py",
            "//lhd",
        ] + ["//inou/prp:%s" % f for f in glob(["tests/imports/*.prp"])],
    )
    for prp_file in glob(["tests/imports/*.prp"])
    if not prp_file.split("/")[-1].startswith("lib_")
]

# 2f-lgimport: the lg: import (compiled lgraph) two-step flow + LEC, plus the
# not-found / port-mismatch diagnostics, exercised from a self-contained script
# (it generates its own .v / .prp fixtures and drives `lhd compile` + `lhd
# check`) through native Slang and the default LEC solver.
sh_test(
    name = "prp-import-lg",
    srcs = ["tests/imports/lg_import_test.sh"],
    data = ["//lhd"],
    deps = ["//inou/yosys:scripts"],
)

# 3f-fluid finish round review: an lg: black-box pipe whose interface carries
# the stage valid taps (`__valid_v1` ..) gets them driven by a conditional caller.
sh_test(
    name = "prp-import-lg-pipe-taps",
    srcs = ["tests/imports/lg_import_pipe_taps_test.sh"],
    data = ["//lhd"],
)

# Separate compilation against ln: closures (lhdsuite compile_pyrope_parallel):
# a generic template re-exported by several ln: emissions loads once; two
# different units with one name stay import-ambiguous.
sh_test(
    name = "prp-import-ln-shared-template",
    srcs = ["tests/imports/ln_shared_template_test.sh"],
    data = ["//lhd"],
)

# What a PLAIN `import("unit")` binds to when that same unit is ALSO supplied as
# a pre-built IR input -- distinct from prp-import-lg above, which covers the
# EXPLICIT `import("lg:name")` form. The contract:
#   no ln:/lg: input -> re-parse the sibling .prp into a fresh LNAST
#   ln: input        -> reuse that LNAST, do NOT re-parse the sibling
# The ln: artifact is built from a DIFFERENT definition of the same unit with a
# distinct output width, so the width the importer instantiates says which
# definition won; `--result-json` inputs says whether the sibling was re-parsed.
# A `lg:` input does NOT override a plain import (the docs define an import as
# the source; a compiled lgraph is reached by `import("lg:unit")`): the
# "lg: wins" half was dropped 2026-10-05.
sh_test(
    name = "prp-import-ir-precedence",
    srcs = ["tests/imports/ir_import_precedence_test.sh"],
    args = [
        "no_ir",
        "ln_only",
    ],
    data = ["//lhd"],
)

# Native simulation fixtures run the testbench and DUT objects with lhd_simrt.
# KNOWN-FAILING sim fixtures (tagged `fixme`, which .bazelrc's
# `--test_tag_filters -fixme` excludes from `bazel test`).
#
# Each is a real design whose asserts capture the CORRECT end-of-tick values --
# taken from Icarus on the netlist LiveHD itself emits, so a fixture going green
# means the sim agrees with LiveHD's own Verilog rather than with a
# hand-derivation -- and each carries CONTROL asserts that pass today, so a
# failure is always attributable to the named bug rather than to a dead
# testbench. An entry here is a known failure and must be removed as part of its
# fix.
#
# The current occupants are todo_sim_pipeline.md's Phase-0 anchors, each written
# WITH its algorithm step so the step has a value-checking regression to land
# against.
# 2026-08-06: emptied. The five occupants all went green in one session —
# slice_ring_through_sub / shift_or_pack_ring (try_slice_read grew the
# And/SRA/identity-wrapper consumer idioms + slice_operand's Set_mask arm),
# whole_array_in_split_callee (port_reach joins write cones of an UNCLOCKED
# memory), neg_flop_in_callee_ring (negedge-only callees on a ring take the
# group path, atomic advance in the parent's fall), and
# chained_clock_gates_mixed_phase (icg_guards' fall_commit flavour + the latch
# high window reading earlier latches' `_din`). Kept as an empty list so the
# next known-failing fixture has a place to land.
_SIM_FIXME = [
    # chained_clock_gates_mixed_phase was PROMOTED out (2026-10-05): the active-low
    # cell is `Clock(clock_pin=, enable=, invert=true)` now.
    #
    # latch_gated_feedback was PROMOTED out: Clock_cell-enabled latches retain
    # their level-sensitive enable/hold mux through every settling phase.
]

[
    sh_test(
        name = "prp-sim-%s" % prp_file.split("/")[-1].split(".")[0],
        srcs = ["tests/pyrope_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:%s)" % prp_file,
        ],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/prplib.py",
            "//inou/prp:tests/prpsim.py",
            "//inou/prp:tests/pyrope_test.py",
            "//inou/prp:%s" % prp_file,
            "//lhd",
        ],
        tags = ["fixme"] if prp_file.split("/")[-1].split(".")[0] in _SIM_FIXME else [],
    )
    for prp_file in glob(["tests/sim/*.prp"])
]

# VERILATOR DIFFERENTIALS. A `tests/sim/` fixture that also carries
# `:verilator: <name>_vtb.cpp` gets a second target that emits its Verilog
# (`inou.cgen.verilog`, NOT `inou.cgen.sim`) and runs the hand-written C++ twin
# under Verilator. The pairing is BY FILE NAME: `tests/sim/verilator/<x>_vtb.cpp`
# pairs with `tests/sim/<x>.prp`, which is what lets bazel find them at load time.
#
# These are the tests that say "`lhd sim` refuses this and the design is fine" —
# so they are NOT in _SIM_FIXME even when their `prp-sim-` twin is. They are
# tagged manual (external simulator): run them explicitly, with
# --test_env=VERILATOR when verilator is not in a standard prefix. A machine
# without verilator SKIPS (prpvsim.py), it does not fail.
[
    sh_test(
        name = "prp-vsim-%s" % twin.split("/")[-1][:-len("_vtb.cpp")],
        srcs = ["tests/pyrope_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:tests/sim/%s.prp)" % twin.split("/")[-1][:-len("_vtb.cpp")],
            "--mode",
            "vsim",
        ],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/prplib.py",
            "//inou/prp:tests/prpvsim.py",
            "//inou/prp:tests/pyrope_test.py",
            "//inou/prp:tests/sim/%s.prp" % twin.split("/")[-1][:-len("_vtb.cpp")],
            "//inou/prp:%s" % twin,
            "//lhd",
        ],
        tags = ["manual", "external-simulator"],
    )
    for twin in glob(["tests/sim/verilator/*_vtb.cpp"])
]

# `:type: verify` fixtures (tests/verify/): the harness drives `lhd formal
# verify` on a single self-contained .prp (design + `formal` blocks) with a
# --workdir, then checks the header expectations against the machine artifacts:
# formal_report.json verdict counts, the simfail_<test>.prp counterexample
# testbench on an expected REFUTE, and the replay outcome (:verify_replay:
# fired = the driven trace re-fires the assert; no-refire = the loud
# free-initial-state warning). Distinct `prp-verify-` prefix.
# latch_negedge_enable was PROMOTED out of this list (2026-10-04): the latch is
# `enable=clk, enable_high=false` on a `Clock` port.
_VERIFY_FIXME = []

[
    sh_test(
        name = "prp-verify-%s" % prp_file.split("/")[-1].split(".")[0],
        srcs = ["tests/pyrope_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:%s)" % prp_file,
        ],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/prplib.py",
            "//inou/prp:tests/pyrope_test.py",
            "//inou/prp:%s" % prp_file,
            "//lhd",
        ],
        tags = ["fixme"] if prp_file.split("/")[-1].split(".")[0] in _VERIFY_FIXME else [],
    )
    for prp_file in glob(["tests/verify/*.prp"])
]

# ── Pyrope ↔ Pyrope LEC groups (`prp-lec-*`) ─────────────────────────────────
#
# `tests/equiv/foo.prp` plus any sibling `foo_<N>.prp` is a GROUP: each numbered
# variant is LEC'd against the base by tests/prplec.py (`--mode lec`). The NAME
# is the whole wiring — no per-test script, no hand-written rule — so a new
# claim about `foo` is one new file. See tests/equiv/README.md for the header
# tags (`:lec_expect:`, `:lec_sweep:`, `:lec_grep:`, …).
_EQUIV_PRP_STEMS = [f.split("/")[-1][:-len(".prp")] for f in glob(["tests/equiv/*.prp"])]

_EQUIV_HDL_STEMS = _EQUIV_HDL.keys()

# A numbered sibling with its OWN golden `.v` is an ordinary Pyrope↔Verilog pair
# that merely happens to be named `foo_2`, not a LEC variant of `foo`: claiming
# it here would delete its `prp-equiv-*`/`prp-statematch-*` targets (silently --
# bazel just emits no target) and replace them with a `prp-lec-foo_2` claim the
# author never wrote. Having no golden of its own is exactly what makes a file a
# variant, so that is the test.
_PRPLEC_VARIANTS = [
    s
    for s in _EQUIV_PRP_STEMS
    if "_" in s and s.rsplit("_", 1)[1].isdigit() and s.rsplit("_", 1)[0] in _EQUIV_PRP_STEMS and s not in _EQUIV_HDL_STEMS
]

# What the Pyrope↔Verilog tiers below must skip: every variant (a variant states
# its claim against the base, and has no golden of its own), plus any base with
# no golden `.v`. A base that DOES have one keeps its ordinary `prp-equiv-*` /
# `prp-statematch-*` targets — the two axes are independent claims.
_PRPLEC_SKIP = ["tests/equiv/%s.prp" % s for s in _PRPLEC_VARIANTS] + [
    "tests/equiv/%s.prp" % s.rsplit("_", 1)[0]
    for s in _PRPLEC_VARIANTS
    if s.rsplit("_", 1)[0] not in _EQUIV_HDL_STEMS
]

# Bases whose variants are each a few seconds of solver work run as ONE
# `prp-lec-<base>` target instead of one per variant: naming the base makes
# `--mode lec` LEC every `<base>_<N>.prp` against it, each with its own header
# tags, and OR the failures (the failing variant is named in the log). The
# `--with-bitfuzz` leg repeats the whole group. A base that is not listed keeps
# one `prp-lec-<variant>` target per variant, so a new variant of an unlisted
# base still needs no BUILD edit. Never list a base or variant that carries
# `:expect_instances:`, `:ln_files:` or `:files:` -- those apply to the NAMED
# file only, which a base-named run would silently reinterpret.
_PRPLEC_GROUPED = [
    "array_bit_assign_rolled",
    "backtick_typecall",
    "clock_identity",
    "dynbit_write",
    "generic_array_top_port",
    "generic_array_xfill_elem",
    "generic_top_default",
    "loop_carry_kinds",
    "loop_lec_index",
    "loop_roll_flat",
    "mem_pair_by_name",
    "obs_dead_bits",
    "obs_live_bits",
    "onehot_step_cex",
    "runtime_index_store_lanes",
    "struct_top_port",
]

[
    sh_test(
        name = "prp-lec-%s" % base,
        srcs = ["tests/pyrope_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:tests/equiv/%s.prp)" % base,
            "--mode",
            "lec",
            # The plain run of every variant, then the whole group again
            # under --bitfuzz.
            "--with-bitfuzz",
        ],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/prplec.py",
            "//inou/prp:tests/prplib.py",
            "//inou/prp:tests/pyrope_test.py",
            "//inou/prp:tests/equiv/%s.prp" % base,
            "//lhd",
        ] + ["//inou/prp:tests/equiv/%s.prp" % v for v in _PRPLEC_VARIANTS if v.rsplit("_", 1)[0] == base],
        # Reserve frontend/solver capacity for wall-clock-bounded formal checks.
        tags = ["cpu:4"],
    )
    for base in _PRPLEC_GROUPED
]

[
    sh_test(
        name = "prp-lec-%s" % variant,
        srcs = ["tests/pyrope_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:tests/equiv/%s.prp)" % variant,
            "--mode",
            "lec",
            # The plain run, then the same variant again under --bitfuzz.
            "--with-bitfuzz",
        ],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/prplec.py",
            "//inou/prp:tests/prplib.py",
            "//inou/prp:tests/pyrope_test.py",
            "//inou/prp:tests/equiv/%s.prp" % variant,
            "//inou/prp:tests/equiv/%s.prp" % variant.rsplit("_", 1)[0],
            "//lhd",
        ],
        # Reserve frontend/solver capacity for wall-clock-bounded formal checks.
        tags = ["cpu:4"],
    )
    for variant in _PRPLEC_VARIANTS
    if variant.rsplit("_", 1)[0] not in _PRPLEC_GROUPED
]

# Equivalence pairs (tests/equiv/<name>.prp + golden <name>.v): the harness
# lowers the .prp to Verilog (tolg path) and formally LECs it against the
# golden with default lhd lec and native Slang. Distinct `prp-equiv-` prefix: equiv/trivial_if
# would otherwise collide with the comptime/trivial_if target name.
#
# This tier — and ONLY this tier — then asks a SECOND engine the same question:
# `inou/yosys/lgcheck` (yosys equiv) on the two Verilog TEXTS, which is what the
# `//inou/yosys:scripts` dep below stages (lgcheck + yosys2 + ware/rtl). It
# catches the one failure mode no native-side test can: a native LEC that
# reports PROVEN while checking nothing. A yosys REFUTATION fails the target;
# an inconclusive or spent-budget result is tolerated (yosys' SAT does not
# scale past small combinational logic). See tests/equiv/README.md,
# "Two engines, one pair", and `:yosys_lec:` / `:yosys_lec_timeout:`.
#
# An equiv pair whose `:type:` also carries `simulation` runs its own `test`
# block (matched_filter's directed pulse-compression check). Listed here, its
# prp-equiv-* targets run only the equivalence (`--mode equiv`) and
# prp-sim-equiv-<stem> below runs the simulation, so no target pays for both
# (matched_filter: ~2.5 s of sim host build next to ~1.5 s of lec + lgcheck),
# and the --bitfuzz leg never reruns a simulation it does not change.
_EQUIV_SIM = [
    "matched_filter",
    "mem_partial_write_lanes",
    "shl_not_wide_amount",
]

# Keep the two independent proofs below the per-test runtime budget. The
# original target remains a suite so requesting it retains both legs.
_EQUIV_SPLIT_BITFUZZ = [
    "mem_dynamic_splice_after_write",
    "mem_partial_write_lanes",
    "mem_partial_write_mixed",
    "shl_not_wide_amount",
]

[
    sh_test(
        name = "prp-equiv-%s%s" % (
            prp_file.split("/")[-1].split(".")[0],
            "-plain" if prp_file.split("/")[-1].split(".")[0] in _EQUIV_SPLIT_BITFUZZ else "",
        ),
        srcs = ["tests/pyrope_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:%s)" % prp_file,
        ] + (
            [] if prp_file.split("/")[-1].split(".")[0] in _EQUIV_SPLIT_BITFUZZ else ["--with-bitfuzz"]
        ) + (
            ["--mode", "equiv"] if prp_file.split("/")[-1].split(".")[0] in _EQUIV_SIM else []
        ),
        data = [
            "//inou/prp:tests/prplib.py",
            "//inou/prp:tests/lec.py",
            # An equiv fixture may also carry `simulation` in its `:type:`, and
            # prplib then imports prpsim. A pair on _EQUIV_SIM never gets there
            # (`--mode equiv`), but one missing from that list still would:
            # without the module here it is only found by leaking through the
            # runfiles symlink into the source tree -- outside the action key,
            # so editing prpsim.py would leave the target falsely (cached) PASSED.
            "//inou/prp:tests/prpsim.py",
            "//inou/prp:tests/pyrope_test.py",
            "//inou/prp:%s" % prp_file,
            "//inou/prp:%s" % _EQUIV_HDL[prp_file.split("/")[-1][:-len(".prp")]],
            "//lhd",
        ] + glob(
            [prp_file[:-len(".prp")] + "/*.prp"],
            allow_empty = True,
        ),
        tags = ["cpu:2"] if prp_file.split("/")[-1].split(".")[0] in _EQUIV_SPLIT_BITFUZZ else [],
        deps = ["//inou/yosys:scripts"],
    )
    for prp_file in glob(
        ["tests/equiv/*.prp"],
        # accum.prp is the aspirational call-site-phase file (stage[N]/@[N]):
        # no test header, no golden .v — it goes live with the call-site phase.
        exclude = [
            # `*_tb.prp` are the generated differential-sim testbenches (prp-simeq-*
            # below), NOT equiv pairs — never let the equiv glob pick them up.
            "tests/equiv/*_tb.prp",
            "tests/equiv/accum.prp",
            # signed_one_bit_cmp was PROMOTED out of this exclude list
            # (2026-08-02): it tracked a 1-bit signed ordered compare reading
            # unsigned, and the cause was cgen's Sext branch appending `[b-1:0]`
            # to a net it had DECLARED as a scalar `reg`. `signed(x#[3]) < 0` is
            # exactly a Sext of one bit, so the emitted select was both illegal
            # Verilog and read back wrong. Sext now consults decl_bits_of() (see
            # tests/equiv/sext_scalar_net). It runs as an ordinary prp-equiv-*
            # pair again, and its standalone target below was deleted.
            # The 2026-07-29 corpus TRACKERS: one minimal repro per remaining
            # hard-failure category, each verified to fail TODAY. They carry no
            # marker in their NAME -- the `fixme` TAG is what marks them -- so
            # they are excluded here and re-emitted with `tags = ["fixme"]`
            # below. Only the six whose
            # FORWARD direction (.prp -> verilog -> LEC) actually breaks are
            # listed; blocking_ff_state and negative_array_index
            # PROVE forward (their .prp is the hardware the Verilog means) and
            # stay in this glob as ordinary, live coverage -- only their
            # Verilog-reading legs are fixme.
            # writer_undefined_mux was PROMOTED out of this exclude list
            # (2026-07-29): it never belonged here. Its `.prp` was the writer's
            # own BROKEN OUTPUT pasted in, reading an undeclared `_mux_1`, so the
            # forward direction failed as a COMPILE ERROR (rc=6) -- not as an
            # equivalence gap. The writer bug is fixed (see the pair's header),
            # the `.prp` is the real hand-written source form of the shape, and
            # all three directions prove; the parser half is pinned by
            # tests/errors/undefined_read_if_expr_arm.prp.
            # tolg_field_read_zero and writer_bad_char were PROMOTED out of this
            # exclude list (2026-07-29), for the same reason writer_undefined_mux
            # was: both `.prp` files held the writer's own BROKEN OUTPUT, so the
            # forward direction failed as a TOKENIZE/COMPILE error rather than as
            # an equivalence gap. Both writer bugs are fixed (see each pair's
            # header -- the nested-mut hoist now carries the declare's type AND
            # its comptime init; module names are backtick-escaped), the `.prp`
            # files are the real source form of each shape, and all three
            # directions prove. The writer half of both is pinned as a TEXT gate
            # by //pass/prp_writer:prp_writer_decl_emit_test.sh.
            # latch_rule_a / latch_rule_b / reg_clock_from_logic MOVED to
            # tests/errors/ (2026-08-08): all three are COMPILE REFUSALS (latch
            # contract rules A and B; the tolg clock whitelist), so there is no
            # equivalence to check and an equiv target could only ever be a
            # fixme placeholder. The errors tier asserts the refusal itself.
            # Phase-aware default LEC handles the promoted phase_* pairs.
            # The five LEC-REFUTED trackers (mem_write_during_reset,
            # async_mem_reset_demoted, reg_decl_init_dropped,
            # selfref_concat_assign, partsel_oob_ascending) were PROMOTED out of
            # this list (2026-10-04): the first four references were the writer's
            # own broken output pasted in (the reader and writer were right; each
            # `.prp` is now the real source form), and partsel_oob_ascending was
            # a genuine reader bug (an entirely out-of-range dynamic select now
            # reads X instead of lowering to a negative shift).
            # divided_clock_decl_order MOVED to tests/errors/ (2026-09-30):
            # ruling 81 makes a register used as a clock a derived clock, an
            # error in Pyrope and in the Verilog reader.
            # bit_selected_clocks{,_1} were PROMOTED out (2026-10-04/05): the `.prp`
            # gates each bit clock with `Clock(clock_pin=, enable=)` and the golden
            # spells real ICGs (_1 gathers them into a clock bus and picks one per
            # bit at compile time, which the reader resolves).
            # comb_array_const_index_read is the same shape of exclusion: it is
            # a MEMORY design, and lgcheck's bounded miter does not run to
            # completion on it (INCONCLUSIVE, not refuted). What it regresses --
            # a const-indexed read of a written comb-array entry folding to the
            # array's init -- is created by the WRITER's per-entry expansion of
            # a whole-array copy, so its coverage lives in the round-trip
            # combined prp-v2prp2v direction, which does run and does decide.
            "tests/equiv/comb_array_const_index_read.prp",
            # NOTE: the three comb-array store-loss trackers
            # (array_store_stale_rhs, arr_comb_mux_const, arr_comb_tmp) were
            # PROMOTED out of this exclude list (2026-07-27). Root cause was
            # upass.ssa copying a >=3-child (tuple_set) store VERBATIM, leaving
            # its VALUE operand on the stale base name after the def had been
            # renamed; see upass_ssa.cpp's is_store arm. All three prove now and
            # run as ordinary prp-equiv-* pairs.
            # The promoted latch and packed-struct pairs run through the
            # same default native Slang LEC path as every other pair.
        ] + _PRPLEC_SKIP,
    )
]

[
    sh_test(
        name = "prp-equiv-%s-bitfuzz" % stem,
        srcs = ["tests/pyrope_test.py"],
        args = ["-i", "$(location tests/equiv/%s.prp)" % stem, "--mode", "equiv", "--bitfuzz"],
        tags = ["cpu:2"],  # lec.py runs two proof workers
        data = [
            "tests/prplib.py",
            "tests/lec.py",
            "tests/prpsim.py",
            "tests/pyrope_test.py",
            "tests/equiv/%s.prp" % stem,
            _EQUIV_HDL[stem],
            "//lhd",
        ],
        deps = ["//inou/yosys:scripts"],
    )
    for stem in _EQUIV_SPLIT_BITFUZZ
]

[
    test_suite(
        name = "prp-equiv-%s" % stem,
        tests = [":prp-equiv-%s-plain" % stem, ":prp-equiv-%s-bitfuzz" % stem]
                + ([":prp-sim-equiv-%s" % stem] if stem in _EQUIV_SIM else []),
    )
    for stem in _EQUIV_SPLIT_BITFUZZ
]

# The simulation leg of each _EQUIV_SIM pair (see above).
[
    sh_test(
        name = "prp-sim-equiv-%s" % stem,
        srcs = ["tests/pyrope_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:tests/equiv/%s.prp)" % stem,
            "--mode",
            "simulation",
        ],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/prplib.py",
            "//inou/prp:tests/prpsim.py",
            "//inou/prp:tests/pyrope_test.py",
            "//inou/prp:tests/equiv/%s.prp" % stem,
            "//lhd",
        ],
    )
    for stem in _EQUIV_SIM
]

# The guard on that guard: the yosys oracle TOLERATES every verdict but a
# counterexample, so a refactor that quietly unhooks it would leave every pair
# above green forever. This drives run_yosys_lec directly over two hand-written
# .v files (no lhd compile, no Pyrope), checks any decided verdict against the
# known pair, tolerates timeouts/inconclusive results, and checks exit mapping
# deterministically so a slow machine does not weaken the harness guard.
sh_test(
    name = "prp-yosys-lec-oracle",
    srcs = ["tests/yosys_lec_oracle_test.py"],
    data = [
        "//inou/prp:tests/lec.py",
        "//inou/prp:tests/prplib.py",
        "//inou/prp:tests/yosys_lec_oracle_test.py",
        # PrpRunner resolves the lhd binary in its constructor, even though this
        # test only exercises the lgcheck subprocess.
        "//lhd",
    ],
    deps = ["//inou/yosys:scripts"],
)

# The two M6 compact-loop LEC regressions that used to live here as hand-written
# sh_tests (`prp-equiv-loop_lec_index_mismatch`, `prp-equiv-loop_lec_mixed_semdiff`)
# are now ORDINARY fixtures of the `prp-lec-*` tier above: loop_lec_index{,_1,_2}
# (descriptor-domain refutation + the P0-P5 certificate) and loop_roll_mixed{,_1}
# (rolled vs unrolled, discharged with no solver call).

# ── state-name correspondence (`prp-statematch-*`) ───────────────────────────
#
# `pass semdiff --stats` over each equiv pair's two lg: libraries: every ref-side
# register and memory must find a counterpart, BY NAME unless the fixture header
# says `:name_match_only: false`. Equivalence and naming are separate claims — a
# pair can be PROVEN equivalent and still spell its state differently — so this
# is its OWN target rather than a post-check of `prp-equiv-*`. Folding them
# together would mean `fixme`-ing a live equivalence proof every time only the
# naming is wrong.
#
# See tests/equiv/README.md for the four gap classes and how to read the output.
# Equiv pairs measured COMBINATIONAL on both sides: `pass semdiff --stats` reports
# `registers ref 0/0` and `memories ref 0/0`, so check_state_match returns early
# (prplib.py: `if all(got.get(k, {}).get("total", 0) == 0 ...)`) and the target
# asserts nothing beyond two compiles that prp-equiv-* and prp-v2prp2v-* already
# make. Measured 2026-09-21 by running --mode statematch over all 319 fixtures:
# 190 printed nothing and exited 0. An EXCLUDE list (not a keep list) on purpose:
# a new equiv fixture then defaults to COVERED rather than silently uncovered.
# A pair whose claim IS that no state appears stays OUT of this list.
_STATEMATCH_COMB = [
    "basic_addition",
    "basic_logic",
    "basic_shifts",
    "basic_wiring",
    "module_cycle_context",
    "and_zero_annihilator",
    "arr2d_dyn_sel",
    "arr_comb_mux_const",
    "arr_comb_tmp",
    "array_bitview_runtime",
    "array_dynamic_overwrite",
    "array_selfref",
    "array_selfref_netinit",
    "array_store_stale_rhs",
    "assign_pattern",
    "backtick_cond_lane_write",
    "bit_sel_sext",
    "bitnot_alias_typed",
    "bitnot_dyn_slice",
    "bitrange_dyn",
    "bitrange_dyn_narrow",
    "bitrange_one_bit",
    "bitrange_open",
    "bitsel_dyn",
    "bitsel_idx",
    "bitset_chain_typed_unknown",
    "bitset_gap",
    "bitset_imm",
    "bitset_mut",
    "bitset_nil",
    "bitset_runtime_index_twice",
    "bounded_while",
    "bounded_while_guard",
    "bundle_port_unread_readback",
    "capture_fold_const",
    "clz_nest",
    "codeblock_expr",
    "comb_default_call",
    "comb_named_tuple_out",
    "comb_print",
    "comb_single_out_op",
    "comb_tuple_out_branch",
    "comptime_signed_array",
    "concat_tuple_lanes",
    "cond_modified_read",
    "condout_const_arms",
    "condout_mixed_arms",
    "condout_seed_uncertain",
    "const_array_arg",
    "const_bit_select",
    "const_nil_cond_bind",
    "disabled_loop",
    "dyn_bit_write_var",
    "dyn_tuple_idxexpr",
    "dyn_tuple_mixed",
    "dyn_tuple_mut_ro",
    "dyn_tuple_pair",
    "dyn_tuple_sel",
    "enum_expression_seed",
    "file_scope_comptime_attr_capture",
    "folded_rotate",
    "func_param_nested_scope",
    "func_ret_reused_in_loop",
    "gen_type_cast",
    "generic_arg_postfix",
    "generic_array_xfill_elem",
    "generic_default_postfix",
    "generic_default_type_shapes",
    "generic_input_bundle",
    "generic_interface_width",
    "generic_lambda_alias_noinline",
    "generic_lambda_nested_scope",
    "generic_loop_port_width",
    "generic_mod",
    "generic_top_default",
    "generic_width_generic_arg",
    "generic_width_tuple_field",
    "hier_value",
    "hotmux_match",
    "hotmux_match_partial",
    "hotmux_unique",
    "if_expr_rhs",
    "implies_cond",
    "implies_ops",
    "imported_alias_port_width",
    "imported_bool_cast",
    "imported_comb_alias_shadow",
    "imported_comb_alias_vs_caller_comb",
    "imported_comb_dead_wire",
    "imported_comb_entity_alias_scope",
    "imported_comb_generic_alias",
    "imported_comb_helper_scope",
    "imported_comb_overload_set",
    "imported_comb_overload_set_file",
    "imported_generic_comb_alias",
    "imported_generic_helper_alias_noinline",
    "imported_generic_helper_scope_noinline",
    "in_named_values",
    "inline_const_default",
    "inline_tuple_scope",
    "inline_wire_output_bitsel",
    "instance_collapse_order",
    "instance_conn_struct_ident",
    "instance_out_struct_ident",
    "io_bundle_nested",
    "io_bundle_selfref",
    "lead_or_chain",
    "lg_rename",
    "local_shadow_comptime_arm",
    "loop_accum",
    "loop_break_leftover",
    "loop_helper_priority",
    "loop_invariant_version",
    "loop_invariant_version_stream",
    "loop_rca_flat",
    "loop_reduce_or",
    "loop_ref_arg_write",
    "loop_ring_own_carry",
    "loop_runtime_break",
    "loop_runtime_break_nested",
    "loop_runtime_continue",
    "match_const_else",
    "match_no_else",
    "mem_mut_array",
    "mem_whole_comb",
    "mod_comp",
    "mod_general",
    "mod_lower",
    "mod_passthru",
    "mod_three",
    "mod_varargs_csa",
    "multi_out_comb",
    "multi_output_one_var",
    "named_tuple_nested_type",
    "named_tuple_port",
    "named_tuple_port_import",
    "neg_const_fold_sum",
    "nested_comb_comptime_capture",
    "nested_comb_generic_capture",
    "nested_comb_in_comb_capture",
    "nested_comb_plain_const_capture",
    "nested_generic",
    "nested_generic_width",
    "nested_lambda_file_const",
    "output_port_bitset",
    "output_tuple_leaf_bitset",
    "overload_dispatch",
    "overload_return_dispatch",
    "packed_assign",
    "packed_carry_chain",
    "packed_field_partial_default",
    "packed_variable_modifiers",
    "partsel_oob_ascending",
    "partsel_oob_descending",
    "port_named_like_module",
    "range_step_value",
    "ready_signal_chain",
    "ready_signal_chain_1",
    "ready_signal_masked",
    "ready_signal_slices",
    "reduce_and",
    "reduce_array",
    "reduce_or",
    "reduce_popcount",
    "reduce_tuple",
    "reduce_wide",
    "reduce_xor",
    "reduction_integer_arithmetic",
    "reserved_word_signal",
    "rt_bool_cast",
    "rt_int_output",
    "rt_sat_s",
    "rt_sat_u",
    "rt_typecast",
    "rt_wrap_noop",
    "rt_wrap_reassign",
    "rt_wrap_s",
    "rt_wrap_sub",
    "rt_wrap_sum",
    "rt_wrap_u",
    "selfref_slice_assign",
    "selfref_thru_comb_sub",
    "selfref_wire",
    "shift_combo_i8",
    "shift_nested_sra",
    "shift_sra_unsigned",
    "short_circuit",
    "signed_bitset_readback",
    "signed_bitwise_mux_arm",
    "signed_divrem_mixed",
    "signed_inline_arithmetic",
    "signed_neg_mux",
    "signed_shift_widen",
    "sim_lg_atomic_feedback",
    "sim_loop_mem_prefetch",
    "sim_loop_mux1h_selfslice",
    "sim_loop_mux_arm",
    "sim_loop_pack_shiftand",
    "sim_loop_packed_bus_group",
    "sim_loop_sbox_bit_selfref",
    "sim_loop_sticky_ripple",
    "sim_packed_selfref_1bit",
    "sim_prp_packed_selfref",
    "sim_sub_nested_comb_feedback",
    "single_bit_arith",
    "spec_types_cast_runtime_zext",
    "splice_merge",
    "sparse_bit_read",
    "sparse_bit_write",
    "split_assign_bits_width",
    "sra_const_range",
    "stream_ssa_tuple_slot",
    "struct_field_chain_disjoint",
    "struct_field_chain_own_lane",
    "struct_init_whole_read",
    "struct_selfref_pattern",
    "subarray_port",
    "subarray_port_1",
    "tolg_field_read_zero",
    "trivial_if",
    "tup_in_match",
    "tup_in_port",
    "tup_out_cond_whole",
    "tup_out_field_arms",
    "tup_out_nested_whole",
    "tup_out_port",
    "tup_port_comb",
    "tup_port_mod",
    "tup_port_nested",
    "tuple_cond_pass_port",
    "tuple_field_bits",
    "tuple_field_cast",
    "tuple_field_instance_collision",
    "tuple_value_cond",
    "type_alias_array",
    "type_bound_generic_port",
    "typed_tuple_const_init",
    "typed_tuple_init_read",
    "uncertain_whole_tuple_write",
    "unsigned_slice_zext",
    "untyped_mux_cond",
    "varargs_add",
    "width_extend_match",
    "wire_comb",
    "wire_cond_driver",
    "wire_cond_match",
    "wire_field_const_forward",
    "wire_lane_written_later",
    "wire_typed",
    "wrap_bitrange_comptime_count",
    "wrap_bitrange_dest",
    "writer_bad_char",
    "writer_undefined_mux",
    "xor_neg_one_unsigned_ctx",
    # 2026-10-17: 47 more pairs whose `--mode statematch` log was blank (no
    # registers or memories on either side), found by the same measurement.
    "array_inferred_sibling_scopes",
    "bitnot_roundtrip",
    "bitnot_unsigned",
    "comb_shorthand_arg_instance",
    "concat_bundle_lanes",
    "dyn_bit_write_blocking",
    "dyn_tuple_const",
    "fn_bitloop_struct_bound",
    "fn_name_value_port",
    "generic_array_elem_bitwrite",
    "generic_depth_default_import",
    "generic_lambda_forward_param",
    "generic_lambda_in_generic",
    "generic_loop_default_import",
    "guard_sub_range",
    "instance_cond_rebind",
    "loop_array_port_ssa_rebuild",
    "loop_index_range_overflow",
    "loop_instance_field",
    "loop_ref_arg",
    "loop_sext_index",
    "loop_triangle_share",
    "mem_rom",
    "mod_varargs_add",
    "nested_capture_scoping",
    "out_bitassign_loop_in_if",
    "overload_shorthand_dispatch",
    "partsel_clip_write",
    "rolled_inline_call_keys",
    "selfref_concat_assign",
    "selfref_rows",
    "sext_scalar_net",
    "signed_mux_arm_sum",
    "signed_one_bit_cmp",
    "spec_calls_gate_runtime",
    "spec_memory_generic_array_port",
    "spec_memory_untyped_elem_array",
    "spec_types_cast_runtime",
    "std_clog2_widths",
    "struct_dyn_write_blocking",
    "synth_tuple_carrier",
    "tuple_wire_port_leaf_name",
    "typed_comb_default_port",
    "untyped_dyn_bit_writes",
    "untyped_range_write_wide_index",
    "verilog_bitnot_context",
    "wrap_typed_local",
]

# State-name pairing cannot apply to these pairs BY DESIGN (README "gap class 4",
# different representation): the pair pins a memory vs the golden's named flops
# (mem_fwd_selfwrite, mem_pending_sync_init) or a narrower flop vs the live slice
# of a wider golden flop (state_window_*, pinned by prp-equiv's lec windows:
# semdiff pairs state by name AND width, so nothing can pair). Excluded
# (2026-10-04) rather than left as permanent fixme placeholders; prp-equiv-* /
# prp-v2prp2v-* carry the real claim.
# (cond_acc left this list with subtask H: the pipe's payload stages are
# per-stage flops with token enables, and its golden keeps the pipe instance.)
# fbuf (3f-fluid F): the golden is the task page's fflop instance with fflop.v
# copied verbatim (shadowq, priv_qValidla2, ... inside instance t); the Pyrope
# fluid flop names its registers t_q, t_shadow, t_valid, t_shadow_valid.
# fbuf_attrs has the same golden shape (fflop.v instance t, clocked by clk1).
# fbuf_noretry pairs its fluid-flop registers by name.
# fbuf_tuple, fraw_stage and fstage_mod (3f-fluid FM) have the same golden
# shape; fraw_stage and fstage_mod also keep their fluid flop in a generated
# `___fstage_…` instance (a fluid stage in a mod or a raw block is a call).
# fpu_add_pipe and fpu_resq_merge (3f-fluid RUL, owner ruling R-A) are the MASC
# FPU's hand-written stage chains with each `stage` as an fflop.v instance.
_STATEMATCH_BY_DESIGN = [
    "fbuf",
    "fbuf_attrs",
    "fbuf_tuple",
    "fpu_add_pipe",
    "fpu_resq_merge",
    "fraw_stage",
    "fstage_mod",
    "mem_fwd_selfwrite",
    "mem_pending_sync_init",
    "state_window_delay",
    "state_window_valid_next",
    "state_window_valid_next_mut",
]

# State-bearing pairs whose `prp-statematch-*` asserts a name pairing another
# kept pair already asserts (2026-10-17). Every member is one array register
# `mem` (or `arr`/`t`) in the Pyrope against the same-named array in the golden:
# the members differ only in `ordering=` / reset_pin / negreset / initial=
# attributes, the init constant, the inferred size or the store/write-port logic,
# none of which touches the name the memory cell carries. Representatives that
# stay: mem_init, mem_init_scalar, mem_ordering_old, mem_two_wr_prio,
# mem_whole_reg, mem_byte_enable_loop, async_mem_reset_demoted and
# spec_memory_{inferred_size,reset_pin}. The fixtures stay: their prp-equiv-*,
# prp-v2prp2v-* and prp-simeq-* targets carry the behaviour.
_STATEMATCH_REDUNDANT = [
    "mem_init_tuple",
    "mem_partial_write_ordering_old",
    "mem_whole_coexist",
    "mem_whole_cond_const",
    "mem_wr_seq_same",
    "spec_memory_bulk_then_lane",
    "spec_memory_default_program",
    "spec_memory_initial_poweron_only",
    "spec_memory_initial_same_ok",
    "spec_memory_negreset",
    "spec_memory_poweron_not_reset",
    "spec_memory_reset_by_type",
    "spec_memory_reset_priority",
]


[
    sh_test(
        name = "prp-statematch-%s" % prp_file.split("/")[-1].split(".")[0],
        srcs = ["tests/pyrope_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:%s)" % prp_file,
            "--mode",
            "statematch",
        ],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/prplib.py",
            "//inou/prp:tests/pyrope_test.py",
            "//inou/prp:%s" % prp_file,
            "//inou/prp:%s" % _EQUIV_HDL[prp_file.split("/")[-1][:-len(".prp")]],
            "//lhd",
        ] + glob(
            [prp_file[:-len(".prp")] + "/*.prp"],
            allow_empty = True,
        ),
    )
    for prp_file in glob(
        ["tests/equiv/*.prp"],
        exclude = [
            # generated differential-sim testbenches, not equiv pairs
            "tests/equiv/*_tb.prp",
            # no header, no golden .v
            "tests/equiv/accum.prp",
        ] + _PRPLEC_SKIP + ["tests/equiv/%s.prp" % s for s in _STATEMATCH_COMB + _STATEMATCH_BY_DESIGN + _STATEMATCH_REDUNDANT],
    )
]

# signed_one_bit_cmp's standalone tracker target was DELETED (2026-08-02): the
# miscompile is fixed and the pair is back in the equiv glob above. The target
# also never actually carried the `fixme` tag its comment claimed, so it had been
# running -- and failing -- in the default `bazel test //...` all along.

# The explicit `fixme` list of equiv trackers (one `prp-equiv-<name>` per entry)
# is EMPTY (2026-10-05): the last occupant, bit_selected_clocks_1, passes (the
# reader resolves a compile-time pick of one clock of a clock bus). A new
# known-failing equiv pair would be listed here again with `tags = ["fixme"]`.

# Native-Pyrope check within v2prp2v. The slang reader lowers each golden
# <name>.v to Pyrope (upass/prp_writer); `lhd lec` recompiles that Pyrope and
# proves it equivalent to the ORIGINAL hand-written <name>.prp
# (NOT the .v) via the in-process cvc5 BMC engine (the default since the
# ind->bmc flip). Proving against the .prp directly sidesteps yosys read_verilog
# gaps on the reference side (e.g. the `'{...}` assignment pattern that blocked
# packed_assign/bitrange_dyn under the old lgyosys/.v gate, both of which now
# pass). Per-side tops come from the reference's :verilog_top: (the emitted
# module) and :pyrope_top: (the original lambda) headers. Each comparison
# requires proof; an internal timeout or outer watchdog failure fails the test.
#
# The remaining gaps still REFUTE for reasons OUTSIDE the prp_writer (the emitted
# Pyrope is correct — lgyosys proves every one of them equivalent). They are
# tagged `fixme` (the repo's known-broken convention; .bazelrc filters `-fixme`
# so `bazel test //...` stays green) with the specific root cause; flipping one
# green is the fix:
#   bazel test //inou/prp:prp-v2prp2v-mem_rom --test_tag_filters=
_V2PRP2V_NATIVE_FIXME = [
    # The SIX phase_* trackers and latch_always_transparent were PROMOTED out of
    # this list (2f-lec / 2f-latch M10 landed). Every refusal they existed to
    # record is gone: `pass.single_edge` is no longer MANDATORY (a decline hands
    # the design to the encoder's read-only four-microstep schedule instead of
    # ending the run), so a latch or negedge flop inside a def, two clock ports
    # tied to one net at every instantiation site, a memory that a rise batch
    # writes and a fall batch reads, a chained clock gate, an active-low
    # (`clk | ~en`) gate whose enable must be sampled before the FALL, and a
    # latch closing on the very edge its reader samples all prove now.
    # latch_enable_hold was PROMOTED out of this list (2026-07-20): the shipped
    # `reg NAME:TYPE:[latch=true]` spelling IS the Pyrope source equivalent of
    # an inferred latch, the fixture was rewritten to it, and the reverse
    # direction passes with native latch encoding.
    # async_reset_enable was PROMOTED out of this list (2026-07-03): the slang
    # reader now demotes an edge-triggered reset with no extractable async rung
    # to a synchronous one (async-reset-as-sync warning), so the .v round-trips.
    # instance_out_struct_ident (instance-output struct dual identity,
    # ExeUnitImp_4 / fp-convert family) was PROMOTED out of this list:
    # assign_to splits a whole value onto the bundle leaves, so the emitted
    # .prp text round-trips (2026-07-03).
    # instance_collapse_order (hierarchical-LEC box-instance pairing) was
    # PROMOTED out of this list: stateless collapsed leaves are now pairing-free
    # (per-def UF congruence), stateful ones pair name-first, and a collapsed-box
    # REFUTE is flat-confirmed before it can fail — see pass/lec/encode.hpp
    # (Comb_box / set_box_keys) and lec_hierarchical's flat confirmation.
    #
    # array_store_stale_rhs was PROMOTED out of this list (2026-07-27): the
    # reference .prp used to recompile through the comb-array store-loss bug, so
    # the (correct) impl side refuted against it. The bug was upass.ssa dropping
    # the rename on a tuple_set store's operands — not a tolg store-din gap, as
    # this entry previously guessed. See the equiv note above.
    # mem_ordering_none was PROMOTED out of this list (2026-07-29): the formal
    # `?` half of the ordering ruling landed. `ordering="none"` now drives a real
    # per-(read,write) `undef` matrix on the Memory cell (graph/cell.cpp pid 15)
    # instead of an all-zeros `fwd` that meant defined-OLD, so the REFERENCE side
    # carries an X bit-plane over the collision window and the existing
    # formal.lec.gold_x=ignore miter excludes it. (The old diagnosis here — "cvc5
    # grounds the x" — was wrong: the golden's `2'bxx` is on the IMPL side, and
    # gold_x masks ref-x only, so nothing was ever excluded.) The reader's
    # "no forwarding, but DEFINED" state moved to the new ordering="old".
    # latch_always_transparent was PROMOTED out of this list (2f-lec M10): an
    # ALWAYS-transparent latch (every path writes it, so tolg wires no `enable`)
    # stores nothing, and the phase schedule now classifies it as exactly that —
    # a COMBINATIONAL BUFFER, encoded as `q = din` rather than as a state cut.
    # pass.single_edge still declines it ("unresolved-commit-class"), but a
    # decline is no longer fatal: the schedule takes over and the pair proves.
    #
    # ── corpus-mined category trackers (2026-07-29) ──────────────────────────
    # One minimal repro per remaining hard-failure category from the
    # ChiGen/ChiBench sweep; the root cause is written at the top of each pair.
    # ALL NINE broke this direction (verilog -> Pyrope, then LEC against the
    # reference .prp) at check-in: three fail the READ itself, six emit Pyrope
    # that does not recompile. All THREE pure prp_writer trackers were PROMOTED
    # out (2026-07-29) -- the writer no longer drops the definition of a `_mux_N`
    # whose consuming store an enclosing mux collapse already folded
    # (writer_undefined_mux), no longer drops a hoisted nested `mut`'s type and
    # comptime init (tolg_field_read_zero), and backtick-escapes module names
    # (writer_bad_char). All three re-parse and this direction proves for each.
    # latch_rule_a / latch_rule_b / reg_clock_from_logic dropped 2026-08-08:
    # both halves moved to tests/errors/, so `tests/equiv/*.v` no longer globs a
    # target for them.
    # negative_array_index PROMOTED out (2026-08-06): prp-v2prp2v-negative_array_index
    # passes — the round trip proves against the golden.
    # The reader/writer map a Verilog ICG (`clk & en`, a latch + AND gate cell) to
    # `Clock(clock_pin=clk, enable=en)`, the active-low gate (`clk | ~en_latch`,
    # transparent while the clock is high) to `Clock(..., invert=true)`,
    # clock-phase latches to `enable=clk, enable_high=false`, and a compile-time
    # pick of one clock of a bus to that clock. phase_clock_gate_invert was
    # PROMOTED out of this list (2026-10-05).
]

# Two goldens cannot be checked against their original Verilog: both available
# yosys readers reject the compound async-reset edge form. Keep the native-only
# v2prp targets for those cases; every other former v2prp target is folded into
# the v2prp2v family below.
[
    sh_test(
        name = "prp-v2prp-%s" % base,
        srcs = ["tests/v2prp2v_test.py"],
        args = [
            "--native-only",
            "-i",
            "$(location //inou/prp:%s)" % _EQUIV_HDL[base],
        ],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/v2prp2v_test.py",
            "//inou/prp:%s" % _EQUIV_HDL[base],
            "//inou/prp:tests/equiv/%s.prp" % base,
            "//lhd",
        ],
        deps = ["//inou/yosys:scripts"],
    )
    for base in [
        "async_negreset_compound",
        "async_reset_enable",
    ]
]

# v2prp2v: the Verilog ROUND TRIP over the same equiv corpus. Each golden <name>.v
# goes all the way THROUGH Pyrope and back --
#   v -> (slang) -> lg -> prp_writer -> .prp -> (inou.prp) -> tolg -> cgen -> v
# -- and default lhd lec compares the result against the ORIGINAL .v.
# The Pyrope legs were added 2026-07-29: the harness used to go slang -> lg ->
# cgen DIRECTLY, skipping upass/prp_writer and the Pyrope re-read, so a writer
# that emitted lossy or un-re-parseable Pyrope passed here while failing
# everywhere else (three such trackers had to be left untagged for exactly that
# reason; they refute now). One run covers the whole corpus round trip.
# Both the emitted-Pyrope check and the original-Verilog check use default
# LEC. Native Slang reads Verilog; unknown results and timeouts fail.
#
# Census 2026-07-27 (lhdsuite array_problem.md): 169 of 179 pairs prove, 5 are
# honest-inconclusive (array_selfref, assign_pattern, io_bundle_nested,
# io_bundle_selfref, packed_assign), 4 are real round-trip miscompiles tracked
# below, 2 cannot be compared by any available reference reader (excluded).
_V2PRP2V_VERILOG_FIXME = [
    # bitrange_dyn was PROMOTED out of this list (2026-07-29). It tracked "z
    # reads 0 where the golden keeps bits (witness a=0x100 base=7 len=7 ->
    # gold z=2, gate z=0)", and the cause was NOT the range lowering: LiveHD's
    # IR was right (the shift-amount pin carries bits:5). cgen folded that
    # amount into the shift as text, and Verilog SELF-determines a shift's
    # amount operand, so the inlined `(len_u + 1)` evaluated at 3 bits and
    # wrapped 8 to 0. Cgen_verilog::shift_amount_expr now pads it. The new
    # bitrange_dyn_narrow pair gates the same hole on the NATIVE `#[lo..=hi]`
    # path, which bitrange_dyn's own widths happened to hide.
    # tup_in_port was PROMOTED out of this list (2026-07-29; its byte-identical
    # twin tuple_in_port has since been removed): it tracked the DIRECT slang ->
    # lg -> cgen path leaving `res` UNDRIVEN (x) where the golden drives a
    # value. Routing this harness through Pyrope (v -> prp -> v) proves it — the
    # writer/recompile legs reconstruct the struct port binding the direct path
    # dropped.
    # arr_comb_tmp was PROMOTED out of this list (2026-07-27): the `t = d` drop
    # was upass.ssa leaving a tuple_set store's VALUE operand on its stale base
    # name, not a slang front-end drop — see the equiv note above.
    #
    # ── corpus-mined category trackers (2026-07-29) ──────────────────────────
    # ALL NINE repros (see _V2PRP2V_NATIVE_FIXME). The three pure prp_writer bugs
    # (tolg_field_read_zero, writer_undefined_mux,
    # writer_bad_char) used to PASS here and were deliberately left
    # untagged, because this direction was the DIRECT slang -> lg -> cgen path
    # and never ran the writer. v2prp2v_test.py now routes through Pyrope
    # (v -> prp -> v), so the writer IS exercised and all three refuted --
    # exactly the point of the change, and all three are FIXED and PROMOTED out
    # (2026-07-29). writer_undefined_mux: the undeclared `_mux_N` read is fixed
    # (mux temporaries keep their own assignment; the writer no longer searches
    # every store for an inline consumer). tolg_field_read_zero: the nested-mut hoist rebuilt the
    # declaration from the NAME alone, so a `mut mem:[2]u4 = (1, 2)` declared
    # inside an `if` came back as `mut mem = 0` -- type and contents both gone.
    # writer_bad_char: module names now go through the same backtick escaper
    # signal names always did. Each pair's header states the root cause; the
    # writer half of the last two is pinned as a TEXT gate by
    # //pass/prp_writer:prp_writer_decl_emit_test.sh.
    # latch_rule_a / latch_rule_b / reg_clock_from_logic dropped 2026-08-08:
    # both halves moved to tests/errors/, so `tests/equiv/*.v` no longer globs a
    # target for them.
    # negative_array_index PROMOTED out (2026-08-06): the round trip proves.
    # The LEC-REFUTED trackers (mem_write_during_reset, async_mem_reset_demoted,
    # async_reset_pin_wire, reg_decl_init_dropped, selfref_concat_assign) were
    # all PROMOTED out (2026-10-04); see the equiv-glob note above.
]

# Goldens that are alpha-equivalent to a kept pair's golden (identical token
# stream once identifiers are renamed; for the const-only pairs, once the sized
# literal VALUES are masked), so every Verilog-driven leg of v2prp2v (slang -> lg,
# lg -> Pyrope, Pyrope -> Verilog and both LECs) repeats a kept target's flow.
# Only the hand-written .prp (the native reference of step 1b) differs, and
# prp-equiv-<stem> still proves that .prp against the same golden, so the fixtures
# and every other target stay. 2026-10-17; the representative that stays follows
# each name.
# Round trips whose native-Pyrope and original-Verilog checks are each a
# memory proof of several seconds: one target per leg keeps both below the
# per-test runtime budget; the suite of the plain name runs both.
_V2PRP2V_SPLIT = [
    "generic_mem_byte_lanes",
    "mem_dynamic_splice_after_write",
    "mem_partial_write_lanes",
]

_V2PRP2V_DUP = [
    "bitsel_idx",  # bitsel_dyn
    "dyn_tuple_mut_ro",  # dyn_tuple_const
    "hotmux_unique",  # dyn_tuple_sel
    "imported_comb_alias_vs_caller_comb",  # imported_comb_alias_shadow
    "imported_comb_entity_alias_scope",  # imported_comb_alias_shadow
    "imported_comb_helper_scope",  # imported_comb_alias_shadow
    "imported_comb_overload_set_file",  # imported_comb_overload_set
    "imported_generic_helper_scope_noinline",  # imported_comb_alias_shadow
    "loop_invariant_version_stream",  # loop_invariant_version
    "mod_template",  # mod_call_mod
    "nested_lambda_file_const",  # nested_comb_in_comb_capture
    "overload_dispatch",  # imported_comb_overload_set
    "pipe3_mul",  # mod_call_pipe
    "pipe_bare",  # pipe1_pass
    "rt_wrap_sub",  # rt_wrap_reassign
    "short_circuit",  # mod_passthru
    "tup_port_mod",  # tup_port_comb
    "type_bound_generic_port",  # mod_passthru (same `assign y = a` as short_circuit)
    "typed_comb_default_port",  # lg_rename
    "wire_comb",  # overload_return_dispatch
    "wire_cond_driver",  # const_nil_cond_bind
]

[
    sh_test(
        name = "prp-v2prp2v-%s%s" % (base, "-" + part if part != "all" else ""),
        srcs = ["tests/v2prp2v_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:%s)" % _EQUIV_HDL[base],
        ] + (["--native-only"] if part == "native" else ["--verilog-only"] if part == "verilog" else []),
        # The sibling .prp supplies the headers and is the native LEC reference.
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/v2prp2v_test.py",
            "//inou/prp:%s" % _EQUIV_HDL[base],
            "//inou/prp:tests/equiv/%s.prp" % base,
            "//lhd",
        ] + glob(
            ["tests/equiv/%s/*.prp" % base],
            allow_empty = True,
        ),
        tags = (["fixme"] if (
            base in _V2PRP2V_NATIVE_FIXME or
            base in _V2PRP2V_VERILOG_FIXME
        ) else []) + (["cpu:2"] if base in _V2PRP2V_SPLIT else []),  # lec.py runs two proof workers
        deps = ["//inou/yosys:scripts"],
    )
    for base in [
        f.split("/")[-1].rsplit(".", 1)[0]
        for f in glob(
            ["tests/equiv/*.v", "tests/equiv/*.sv"],
            exclude = [
                # generated differential-sim golden drivers, not equiv goldens
                "tests/equiv/*_tb.v",
                "tests/equiv/*_tb.sv",
                # No available reference reader can ingest these two goldens:
                # yosys read_verilog hard-errors on the compound async-reset
                # edge list ('Multiple edge sensitive events'), and yosys-slang
                # fails compilation on them too — the round trip cannot even
                # be compared. Their coverage stays with the equiv_slang /
                # v2prp directions.
                "tests/equiv/async_negreset_compound.v",
                "tests/equiv/async_reset_enable.v",
            ] + ["tests/equiv/%s.v" % s for s in _V2PRP2V_DUP],
        )
    ]
    for part in (["native", "verilog"] if base in _V2PRP2V_SPLIT else ["all"])
]

[
    test_suite(
        name = "prp-v2prp2v-%s" % base,
        tests = [":prp-v2prp2v-%s-%s" % (base, part) for part in ["native", "verilog"]],
    )
    for base in _V2PRP2V_SPLIT
]

# lhd-sim known-failing trackers. These are separate from `prp-equiv-*`: the
# paired .prp/.v files live in tests/equiv and LEC where possible, but these
# fixme targets exercise the actual SIM failure category.
[
    sh_test(
        name = "prp-simfail-%s" % name,
        srcs = ["tests/equiv_sim_fail_test.py"],
        args = [
            "--mode",
            mode,
            "--prp",
            "$(location //inou/prp:tests/equiv/%s.prp)" % name,
        ],
        data = [
            "//inou/prp:tests/equiv_sim_fail_test.py",
            "//inou/prp:tests/equiv/%s.prp" % name,
            "//inou/prp:tests/equiv/%s.v" % name,
            "//lhd",
        ],
    )
    for name, mode in {
        "sim_lg_atomic_feedback": "lg-emit",
        # SIM-side pin of the fp-convert fail family (FCVT/FPCVT/FP_INCVT/
        # CVT32ModuleS0/ByteMaskTailGen — instance-output struct dual
        # identity). FIXED 2026-07-03 (assign_to splits the bound value onto
        # the bundle leaves); green together with its prp-v2prp2v companion.
        "instance_out_struct_ident": "v2prp-sim",
    }.items()
]

# prp-yvr: the `--reader yosys-verilog` direction. The slang/pyrope tests above
# CANNOT catch the XiangShan MISCOMPILE class whose root cause is LiveHD's
# yosys-verilog front end (slang reads it correctly — verified sl=OK yv=BAD by
# xs/attribute2.sh), so this drives each minimal golden through
# `--reader yosys-verilog` and LECs the result vs the source. clz_nest (a deep
# nested-ternary terminal constant, the CLZ_28/lzc/CMOUnit cluster) is the seed
# regression and now PROVES; add more yosys-verilog reader repros here.
[
    sh_test(
        name = "prp-yvr-%s" % base,
        srcs = ["tests/yvr_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:%s)" % _EQUIV_HDL[base],
        ],
        data = [
            "//inou/prp:tests/yvr_test.py",
            "//inou/prp:%s" % _EQUIV_HDL[base],
            "//lhd",
        ],
        deps = ["//inou/yosys:scripts"],
    )
    for base in [
        "clz_nest",  # deep nested-ternary terminal constant (now proven)
    ]
]

# prp->verilog->prp round trip (the random Pyrope round-trip fuzz direction):
# the emitted Verilog AND the Pyrope regenerated from it must both prove
# equivalent to the source. Every tests/p2v2p/ fixture is a minimized fuzz find.
#
# The fixtures run as THREE shards (`prp-p2v2p-shard0..2`, round-robin over the
# sorted fixture list) instead of one bazel target each (2026-10-17): p2v2p_test.py
# takes several `-i` fixtures, runs every one of them (both LEC legs each, never
# stopping at the first failure) and prints one `<name> - p2v2p - success|FAILED`
# line per fixture, so a failure still names the fixture in the log. A new fuzz find
# dropped into tests/p2v2p/ joins a shard through the glob; no BUILD edit.
_P2V2P_FIXTURES = sorted(glob(["tests/p2v2p/*.prp"]))

_P2V2P_SHARDS = 3

[
    sh_test(
        name = "prp-p2v2p-shard%d" % i,
        srcs = ["tests/p2v2p_test.py"],
        args = ["-i"] + ["$(location //inou/prp:%s)" % f for f in _P2V2P_FIXTURES[i::_P2V2P_SHARDS]],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/p2v2p_test.py",
            "//lhd",
        ] + ["//inou/prp:%s" % f for f in _P2V2P_FIXTURES[i::_P2V2P_SHARDS]],
        deps = ["//inou/yosys:scripts"],
    )
    for i in range(_P2V2P_SHARDS)
]

# prp->prp round-trip: a Pyrope source re-emitted through pass.prp_writer must
# recompile and LEC against its golden .v (the FORWARD companion of v2prp2v).
# This locks in the constructs the writer fully supports — the pipeline
# (`stage[N]` / `@[N]`), `type_spec`, `tuple_concat`.  Curated allow-list: the
# prp->prp writer path is still maturing (many equiv pairs emit clean Pyrope
# that is not yet logically equivalent, and a handful hit unimplemented nodes
# the safety net now hard-fails — both tracked in todo/livehd/2w-prp_writer).
# Add a name here once its prp->prp round-trip LEC-passes.
#
# The stems run in GROUPS, one `prp-p2p-<group>` target each (2026-10-17):
# p2p_test.py takes several `-i` fixtures, runs every one of them (never
# stopping at the first failure) and prints one `<name> - p2p - success|FAILED`
# line per fixture, so a failure still names the fixture in the log. The memory
# partial-write / splice stems are kept apart from the cheap ones so their LEC
# budgets (20 s each) do not stack in one target.
_P2P_GROUPS = {
    "pipeline": [
        "mod_mul_add",  # top discovers its two emitted sibling pipes
        "mod_twopaths",  # registered-output timing regression (R8 A)
        "mod_varargs_add",  # monomorphized sibling uses a bare import alias
        "mod_varargs_csa",  # nested monomorphized sibling callees
        "pipe_varargs_add",  # pipe form of the monomorphized sibling path
        "mod_call_pipe",  # pipe inlined into a mod: stage[N] + @[N]
        "pipe1_pass",  # bare pipe passthrough
        "pipe2_two_out",  # multi-output pipe
        "pipe3_mul",  # multi-stage arithmetic pipe
        "pipe_range",  # pipe[A..=B] range depth
        "pipe_state_acc",  # pipe with feedback state
        "mod_delay3",  # @[N] landing-cycle on a mod output
        "reg_out_feedforward",  # feedforward reg output
    ],
    "misc": [
        "concat_array_lane",  # runtime array `concat` lane -> per-entry shift/or
        "bitnot_unsigned",  # ruling 26 typed `~`: the writer spells each flip width
        "verilog_bitnot_context",  # Verilog context-widened `~` through a Pyrope re-emit
        "bitnot_roundtrip",  # untyped names, template inputs, runtime-position selects
        "comb_default_call",  # ruling 39: a comb input default computed through a call
        "bitnot_alias_typed",  # rulings 38/44: a `const` alias of a typed value keeps its type for `~`
        "dyn_bit_write_var",  # a runtime-position `w#[b] = v` into a variable re-emits as one
        "mem_replay_crossref",  # replayed same-cycle reads feeding later writes of other memories
        "mem_replay_whole_copy",  # a whole-array copy of a replayed (and of an "old") memory
    ],
    "mem-partial": [
        "mem_partial_write_ordering_old",  # a memory partial write re-emits as `mem[i]#[..] = v`
        "mem_partial_write_mixed",  # ... at a computed index, re-lowered once per read and store
        "mem_partial_write_update",  # ... next to a reset value and a whole-array clear
        "mem_bulk_vs_entry_order",  # whole-array stores keep their program order against entry writes
    ],
    "mem-splice": [
        "mem_dynamic_splice_after_write",  # a runtime-position `mem[i]#[b] = v` re-emits as one
        "mem_dynamic_splice_bounds",  # runtime part selects clipped to the word on both sides
    ],
}

[
    sh_test(
        name = "prp-p2p-%s" % group,
        srcs = ["tests/p2p_test.py"],
        args = ["-i"] + ["$(location //inou/prp:tests/equiv/%s.prp)" % base for base in bases],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/p2p_test.py",
            "//lhd",
        ] + [
            "//inou/prp:tests/equiv/%s.prp" % base
            for base in bases
        ] + [
            "//inou/prp:%s" % _EQUIV_HDL[base]
            for base in bases
        ],
        deps = ["//inou/yosys:scripts"],
    )
    for group, bases in _P2P_GROUPS.items()
]

# Differential simulation equivalence (prp-simeq-<name>): for each equiv pair a
# generated `<name>_tb.v` (Icarus) + `<name>_tb.prp` (`lhd sim`) drive the DUT
# and its golden Verilog with the SAME 64-bit-LCG constrained-random stimulus for
# 1000 cycles and fold every cycle's outputs into one 62-bit rolling signature.
# The `<name>_tb.prp` (a `:type: simulation` test that imports the `pub` DUT
# lambda) bakes the Icarus golden signature and asserts equality -- so this is the
# `lhd sim` C++ codegen (inou.cgen.sim) checked against an independent oracle.
#
# TWO PHASES (see tests/equiv/README_simeq.md): SETUP regenerates both `_tb`
# files + the baked golden via `inou/prp/tests/gen_equiv_tb.py --setup` (needs
# iverilog; only when a pair is added or its logic/interface changes). The
# regression below is phase RUN -- it recompiles the DUT to C++ and checks the
# baked golden, no Verilog needed. Like prp-sim, it uses lhd sim with declared
# runtime dependencies and no nested Bazel. The `_tb.prp` imports its sibling
# `<name>.prp`, so BOTH are runfiles.
_SIMEQ = [
    "arr2d_dyn_sel",
    "array_selfref",
    "async_reset_enable",
    "bit_sel_sext",
    "bitrange_dyn",
    "bitrange_open",
    "bitsel_idx",
    "bitset_gap",
    "bitset_imm",
    "bitset_mut",
    "bitset_nil",
    "bitset_reg",
    "clz_nest",
    "codeblock_expr",
    "comb_single_out_op",
    "cond_modified_read",
    "condout_const_arms",
    "condout_mixed_arms",
    "dyn_tuple_const",
    "dyn_tuple_idxexpr",
    "dyn_tuple_pair",
    "flop_reset_matrix",
    "generic_mod",
    "hier_value",
    "hotmux_match",
    "hotmux_match_partial",
    "hotmux_unique",
    "if_expr_rhs",
    "implies_cond",
    "implies_ops",
    "lead_or_chain",
    "lg_rename",
    "loop_accum",
    "matched_filter",
    "match_const_else",
    "match_no_else",
    "mem_const_idx",
    "mem_init",
    "mem_init_scalar",
    "mem_init_tuple",
    "mem_pending_sync_init",
    "mem_whole_cond_const",
    "mem_write_only",
    "mod_acc_state",
    "mod_call_mod",
    "mod_call_pipe",
    "mod_comp",
    "mod_counter",
    "mod_delay3",
    "mod_lower",
    "mod_mixed_out",
    "mod_mul_add",
    "mod_mux_aligned",
    "mod_passthru",
    "mod_three",
    "mod_twopaths",
    "mod_varargs_add",
    "mod_varargs_csa",
    "multi_out_comb",
    "overload_dispatch",
    "overload_return_dispatch",
    "packed_assign",
    "pipe1_pass",
    "pipe2_two_out",
    "pipe3_mul",
    "pipe_range",
    "pipe_stage_reg",
    "pipe_state_acc",
    "pipe_varargs_add",
    "const_bit_select",
    "mem_multidim_init",
    "mem_multidim_rw",
    "mem_mut_array",
    "mem_pending_reset_restore",
    "mem_whole_coexist",
    "mem_whole_comb",
    "mem_whole_reg",
    "reduce_and",
    "reduce_or",
    "reduce_popcount",
    "reduce_xor",
    "reg_delay_init",
    "reg_hold_empty_elif",
    "reg_hold_match",
    "reg_hold_no_else",
    "reg_out_feedforward",
    "reg_tuple_reset",
    "rt_bool_cast",
    "rt_int_output",
    "rt_sat_s",
    "rt_sat_u",
    "rt_typecast",
    "rt_wrap_sub",
    "rt_wrap_sum",
    "rt_wrap_u",
    "shift_combo_i8",
    "sim_prp_packed_selfref",
    "sim_packed_selfref_1bit",
    "sim_loop_sticky_ripple",
    "sim_loop_pack_shiftand",
    "sim_loop_packed_bus_group",
    "sim_loop_mux1h_selfslice",
    "sim_loop_sbox_bit_selfref",
    "sim_loop_mem_prefetch",
    "sim_sub_stateful_feedback",
    "sim_sub_nested_comb_feedback",
    "sim_loop_mux_arm",
    "sim_sub_mealy_feedback",
    "shift_nested_sra",
    "shift_sra_unsigned",
    "signed_one_bit_cmp",
    "splice_merge",
    "trivial_if",
    "varargs_add",
    "wire_reg",
    "wire_reset",
    "wire_ring",
    "wire_typed",
]

# Known-failing differential-sim trackers (tagged `fixme` so `bazel test //...`
# (-fixme) stays green). Each is a real inou.cgen.sim gap the harness SURFACES --
# fixing the codegen (not the test) flips it green:
#   * sim_lg_atomic_feedback : a false combinational loop through an ATOMIC comb
#       Sub instance (its output feeds back into one of its own inputs via parent
#       logic). Needs Stage-1 selective flatten of the offending instance before
#       cgen.sim. Tracked in cgen_sim_false_comb_loop. (Fixed since; its flat-form
#       simeq twin was dropped -- same function as sim_sub_nested_comb_feedback --
#       and prp-simfail-sim_lg_atomic_feedback pins the hierarchical form.)
#   * sim_prp_packed_selfref (NOW FIXED, promoted to _SIMEQ): a false WORD-level
#       cycle -- a packed value whose read slice and written slice are independent,
#       but the sim scheduled the whole packed word as one object. cgen_sim now
#       redirects each disjoint Get_mask slice-read of an Or-of-disjoint-ranges net
#       to the single operand driving it (split_packed_selfref_wires).
#   * async_reset_enable (NOW FIXED, promoted to _SIMEQ): the golden's reset
#       is edge-triggered under a compound guard; the slang reader demotes it
#       to a synchronous reset (async-reset-as-sync), and the _tb.prp import
#       binding no longer collides with the `pipe` keyword (gen_equiv_tb.py
#       PRP_KEYWORDS guard -> `pipe_`).
#   * gen_type_cast (NOW FIXED, promoted to _SIMEQ, since dropped from _SIMEQ as a
#       duplicate bench -- prp-equiv-gen_type_cast still proves the binding): the
#       generic `T(a)` constructor cast now binds+lowers (todo 3g subtask A).
# Run one: bazel test //inou/prp:prp-simeq-<name> --test_tag_filters=
_SIMEQ_FIXME = []

[
    sh_test(
        name = "prp-simeq-%s" % base,
        srcs = ["tests/pyrope_test.py"],
        args = [
            "-i",
            "$(location //inou/prp:tests/equiv/%s_tb.prp)" % base,
        ],
        data = [
            "//inou/prp:tests/lec.py",
            "//inou/prp:tests/prplib.py",
            "//inou/prp:tests/prpsim.py",
            "//inou/prp:tests/pyrope_test.py",
            "//inou/prp:tests/equiv/%s_tb.prp" % base,
            "//inou/prp:tests/equiv/%s.prp" % base,
            "//lhd",
        ],
        tags = [] if base in _SIMEQ else ["fixme"],
    )
    for base in _SIMEQ + _SIMEQ_FIXME
]

filegroup(
    name = "generic_tuple_register_fixture",
    srcs = [
        "tests/equiv/generic_tuple_register.prp",
        "tests/equiv/generic_tuple_register.v",
        "tests/equiv/generic_tuple_register/cell.prp",
        "tests/equiv/generic_tuple_register/packed.v",
    ],
    visibility = ["//lhd/tests:__pkg__"],
)

sh_test(
    name = "lec_harness",
    srcs = ["tests/lec_test.py"],
    data = ["tests/lec.py"],
)

sh_test(
    name = "prplib_harness",
    srcs = ["tests/prplib_test.py"],
    data = ["tests/lec.py", "tests/prplib.py"],
)

# Fixture lists are shared by per-case targets and the broad integration suite.
_ROUNDTRIP_SOURCES = glob(["tests/equiv/roundtrip/*.prp"])

_SYNTH_SOURCES = glob(
    [
        "tests/abc/*.prp",
        "tests/abc/*.v",
        "tests/abc/*.sv",
        "tests/abc/*.json",
    ],
    allow_empty = True,
    exclude = ["tests/abc/*_ref.v"],
)

# Several cheap, independent bases may share ONE `lec-group-<name>` target: its
# `prplec.py` call names each base, which LECs every numbered sibling of it
# (`reset_capture.v` -> `_1`, `_2`, `_3`) with that variant's own header tags,
# and ORs the failures. A base listed here no longer gets per-variant `lec-*`
# targets; an unlisted base keeps one target per variant, so a brand-new fixture
# still needs no BUILD edit (a new variant of a grouped base is picked up
# automatically).
_LEC_GROUPS = {
    "muxopt_misc": [
        "muxopt_context.v",
        "muxopt_hier_tree.sv",
        "muxopt_lru_select.v",
        "muxopt_width.v",
        "pack_local.prp",
        "psigned.v",
        "pstruct.v",
        "signed_mem_din.prp",
        "streaming.v",
    ],
    "reset_seq": [
        "reset_capture.v",
        "unreset_prologue.v",
        "reset_bank_split.v",
        "seqbox.v",
        "seqbox_stall.v",
    ],
}

_LEC_GROUPED_BASES = ["tests/equiv/lec/" + base for bases in _LEC_GROUPS.values() for base in bases]

_LEC_SOURCES = [
    src
    for src in glob(
        [
            "tests/equiv/lec/*.v",
            "tests/equiv/lec/*.sv",
            "tests/equiv/lec/*.prp",
        ],
        allow_empty = True,
    )
    if "_" in src.rsplit(".", 1)[0] and src.rsplit(".", 1)[0].rsplit("_", 1)[1].isdigit() and
       (src.rsplit(".", 1)[0].rsplit("_", 1)[0] + "." + src.rsplit(".", 1)[1]) not in _LEC_GROUPED_BASES
]

# Integration fixtures, not one-off scripts. Each new source adds a target.
[sh_test(
    name = "prp-roundtrip-%s" % src.split("/")[-1][:-4],
    srcs = ["tests/integration.py"],
    args = [
        "roundtrip",
        "$(location %s)" % src,
    ],
    data = [
        src,
        "tests/lec.py",
        "//lhd",
    ],
    tags = ["cpu:4"],
) for src in _ROUNDTRIP_SOURCES]

# One target per fixture runs every technology mapper in turn: `prp-synth-<stem>`
# maps with ABC and then with pass.usyn (`--set synth.mapper=usyn`), compiling
# the source once. Adding a design still needs no runner or BUILD edit, and a
# new mapper is one more comma item in _SYNTH_MAPPERS -- the equivalence claim
# is the mapper-agnostic part.
_SYNTH_MAPPERS = "abc,usyn"

[sh_test(
    name = "prp-synth-%s" % src.split("/")[-1].rsplit(".", 1)[0],
    srcs = ["tests/integration.py"],
    args = [
        "synth",
        "$(location %s)" % src,
        _SYNTH_MAPPERS,
    ],
    data = [
        "tests/lec.py",
        ":equiv_tests",
        "//lhd",
    ] + glob(["tests/abc/*"]),
    env_inherit = ["PATH"],
) for src in _SYNTH_SOURCES if src.split("/")[-1] != "pipeline.prp"]

# The pipeline fixture covers two libraries and two mappers. Each independent
# pair retains both graph and emitted-Verilog equivalence obligations. Its
# `:usyn_set:` caps the per-endpoint/pair search work (2M, default 16M): USYN
# exhausts its default caps on this small multiplier, ~30 s of a -c dbg run that
# tripped the harness's 45 s per-command guard under load; every USYN phase
# still runs (137 -> 138 test_qn cells).
[sh_test(
    name = "prp-synth-pipeline-" + mapper + "-" + lib,
    srcs = ["tests/integration.py"],
    args = ["synth", "$(location tests/abc/pipeline.prp)", mapper, "--lib", lib],
    data = ["tests/lec.py", ":equiv_tests", "//lhd"] + glob(["tests/abc/*"]),
    env_inherit = ["PATH"],
) for mapper in ["abc", "usyn"] for lib in ["test", "test_qn"]]

test_suite(
    name = "prp-synth-pipeline",
    tests = [":prp-synth-pipeline-" + mapper + "-" + lib for mapper in ["abc", "usyn"] for lib in ["test", "test_qn"]],
)


# Verilog/Pyrope LEC soundness cases use the same numbered-variant harness.
[
    sh_test(
        name = "lec-%s" % src.split("/")[-1].rsplit(".", 1)[0],
        srcs = ["tests/prplec.py"],
        args = ["$(location %s)" % src],
        data = [
            "tests/lec.py",
            "tests/prplib.py",
            "//lhd",
        ] + glob(["tests/equiv/lec/*"]),
        tags = ["cpu:4"],
    )
    for src in _LEC_SOURCES
]

# One target per `_LEC_GROUPS` entry: same script and data as `lec-<variant>`,
# with each grouped base named so all of its variants run.
[
    sh_test(
        name = "lec-group-%s" % group,
        srcs = ["tests/prplec.py"],
        args = ["$(location tests/equiv/lec/%s)" % base for base in bases],
        data = [
            "tests/lec.py",
            "tests/prplib.py",
            "//lhd",
        ] + glob(["tests/equiv/lec/*"]),
        tags = ["cpu:4"],
    )
    for group, bases in _LEC_GROUPS.items()
]

# The suite expands automatically as new fixtures arrive. Synthesis cases run
# exclusively; ordinary proof and writer targets retain per-fixture isolation.
test_suite(
    name = "integration",
    tests = [":prp-roundtrip-" + src.split("/")[-1][:-4] for src in _ROUNDTRIP_SOURCES] +
            [":prp-synth-" + src.split("/")[-1].rsplit(".", 1)[0] for src in _SYNTH_SOURCES] +
            [":lec-" + src.split("/")[-1].rsplit(".", 1)[0] for src in _LEC_SOURCES] +
            [":lec-group-" + group for group in _LEC_GROUPS] +
            [":prp-lec-" + variant for variant in _PRPLEC_VARIANTS if variant.rsplit("_", 1)[0] not in _PRPLEC_GROUPED] +
            [":prp-lec-" + base for base in _PRPLEC_GROUPED] + [":lec_harness"],
)
