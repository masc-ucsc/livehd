#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# FAIL policy: a refuted (definitive counterexample) formal property —
# assert / assume / Hotmux one-hotness — is RECORDED as a build error and the
# build fails (exit != 0), but the compile CONTINUES so cgen still emits the
# design with the failing check kept as a runtime check (never elided, never
# used to optimize). The diagnostic carries the counterexample and a hint that a
# different top-level instantiation may change the result. pass.formal runs as a
# none|fast|normal mode step in `lhd compile` (default fast): fast
# = induction (catches combinational refutations, defers stateful ones to runtime);
# normal = BMC-intent (also trusts stateful refutations). Cases 1-4 exercise compilation; cases 5-7 pin the mode behavior.

set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_formal_fail_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# compile_graph <name> : compile $W/<name>.prp through the standard pipeline + emit verilog/diag.
# Sets globals: RC, DIAG (jsonl path), VOUT (verilog path).
compile_graph() {
  local n="$1"
  DIAG="$W/$n.jsonl"
  VOUT="$W/$n.v"
  "$LHD" compile "$W/$n.prp" --workdir "$W/$n" \
    --emit "verilog:$VOUT" --emit "diagnostics:$DIAG" >/dev/null 2>&1
  RC=$?
}

# compile_case <prp> <tag> <extra args...> : compile $W/<prp>.prp tagged <tag>
# (the default fast formal mode runs unless overridden).
# Sets globals: RC, DIAG, VOUT.
compile_case() {
  local prp="$1" tag="$2"
  shift 2
  DIAG="$W/$tag.jsonl"
  VOUT="$W/$tag.v"
  "$LHD" compile "$W/$prp.prp" --workdir "$W/$tag" \
    --emit "verilog:$VOUT" --emit "diagnostics:$DIAG" "$@" >/dev/null 2>&1
  RC=$?
}

# ---------------------------------------------------------------------------
# 1. A refuted `assert` over free inputs: FAIL recorded, build fails, but the
#    netlist is still emitted with the runtime assert KEPT.
# ---------------------------------------------------------------------------
cat >"$W/assert_fail.prp" <<'EOF'
comb chk(a:U8, b:U8) -> (x:U8) {
  assert(a != b, "a and b must differ")
  wrap x = a + b
}
EOF
compile_graph assert_fail
[ "$RC" -ne 0 ] || fail "refuted assert must fail the build (got rc=0)"
grep -q '"code":"assert-refuted"' "$DIAG" || fail "missing assert-refuted diagnostic: $(cat "$DIAG")"
grep -q 'counterexample:' "$DIAG" || fail "assert-refuted must include a counterexample: $(cat "$DIAG")"
grep -q 'a and b must differ' "$DIAG" || fail "assert-refuted must carry the user message: $(cat "$DIAG")"
grep -q 'different top-level instantiation' "$DIAG" || fail "assert-refuted must hint at a different top: $(cat "$DIAG")"
[ -s "$VOUT" ] || fail "compile must CONTINUE and still emit the netlist on a refuted assert"
grep -q 'assert (' "$VOUT" || fail "the failing assert must be KEPT as a runtime check in the netlist: $(cat "$VOUT")"
grep -q 'a and b must differ' "$VOUT" || fail "runtime assert must keep its \$error message: $(cat "$VOUT")"
# Exercise the emitted checker independently of the formal result. Initial
# inputs differ. The first change settles in the same time slot. Only
# the second, sustained equality must fail.
if [[ ${LHD_EXTERNAL_SIM:-0} == 1 ]]; then
  cat >"$W/check.sv" <<'SV'
module bench;
  reg [7:0] a = 1, b = 2;
  chk dut(.a, .b);
  initial begin
    #1 b = 1;
    wait (dut.x == 2);
    b = 2;
    #1 b = 1;
    #2 b = 2;
    #2 $finish;
  end
endmodule
SV
  iverilog -g2012 -s bench -o "$W/check" "$W/check.sv" "$VOUT" || fail "cannot compile emitted assertion"
  vvp "$W/check" >"$W/check.log" || fail "cannot run emitted assertion"
  [[ $(grep -c 'ERROR: .*a and b must differ' "$W/check.log") == 1 ]] &&
    grep -q 'Time: 2 ' "$W/check.log" || fail "runtime assertion sampled at the wrong time: $(cat "$W/check.log")"
fi


# ---------------------------------------------------------------------------
# 2. A child `assume` refuted at its real call-site binding: same FAIL policy
#    as a selected-top IO assume (every plain assume is checked), but here the
#    refute comes from the parent's actual binding, not from a free input.
# ---------------------------------------------------------------------------
cat >"$W/assume_fail_sub.prp" <<'EOF'
pub comb chk(a:U8, b:U8) -> (x:U8) {
  assume(a != b)
  wrap x = a + b
}
EOF
cat >"$W/assume_fail.prp" <<'EOF'
const assume_fail_sub = import("assume_fail_sub")
comb assume_fail(a:U8) -> (x:U8) {
  x = assume_fail_sub.chk(a=0, b=0).x
}
EOF
compile_graph assume_fail
[ "$RC" -ne 0 ] || fail "a parent binding that refutes its child assume must fail the build (got rc=0)"
grep -q '"code":"assume-refuted"' "$DIAG" || fail "missing assume-refuted diagnostic: $(cat "$DIAG")"
[ -s "$VOUT" ] || fail "compile must CONTINUE and still emit the netlist on a refuted assume"
grep -q 'assume (' "$VOUT" || fail "the failing assume must be KEPT as a runtime check in the netlist: $(cat "$VOUT")"

# ---------------------------------------------------------------------------
# 3. An overlapping `unique if` (Hotmux one-hotness refuted): the old hard
#    .fatal() path is gone — same FAIL policy (record + continue + emit).
# ---------------------------------------------------------------------------
cat >"$W/hotmux_fail.prp" <<'EOF'
comb chk(p:Bool, q:Bool) -> (y:U8) {
  mut y = 0
  unique if p { y = 1 } elif q { y = 2 }
}
EOF
compile_graph hotmux_fail
[ "$RC" -ne 0 ] || fail "refuted Hotmux one-hotness must fail the build (got rc=0)"
grep -q '"code":"onehot-violated"' "$DIAG" || fail "missing onehot-violated diagnostic: $(cat "$DIAG")"
[ -s "$VOUT" ] || fail "compile must CONTINUE (not fatal-abort) and still emit on a refuted Hotmux"

# ---------------------------------------------------------------------------
# 3b. pass.satopt keeps every observable check: the
#     overlapping `unique if` feeds only an arm satopt proves never selected,
#     so its data becomes dead -- the exclusivity obligation still fails the
#     build. A failing assert survives satopt the same way.
# ---------------------------------------------------------------------------
cat >"$W/hotmux_masked.prp" <<'EOF'
comb chk(p:Bool, q:Bool, a:U8, x:U8) -> (y:U8) {
  mut t = 0
  unique if p { t = 1 } elif q { t = 2 }
  y = if x == x + 1 { t } else { a }
}
EOF
compile_case hotmux_masked hotmux_masked_satopt --set pass.satopt=true
[ "$RC" -ne 0 ] || fail "satopt must not hide an overlapping unique-if whose data it proved dead (got rc=0)"
grep -q '"code":"onehot-violated"' "$DIAG" || fail "missing onehot-violated diagnostic after satopt: $(cat "$DIAG")"
grep -q 'proven constant' "$W/hotmux_masked_satopt"/logs/*pass_satopt*.log \
  || fail "satopt did not see the masked arm, so this case tests nothing"
grep -q ' 1 proven constant' "$W/hotmux_masked_satopt"/logs/*pass_satopt*.log \
  || fail "satopt did not prove the masking select constant: $(cat "$W/hotmux_masked_satopt"/logs/*pass_satopt*.log)"
cat >"$W/assert_satopt.prp" <<'EOF'
comb chk(a:U8, x:U8) -> (y:U8) {
  wrap y = if x == x + 1 { a + 1 } else { a }
  assert(a != 7)
}
EOF
compile_case assert_satopt assert_satopt --set pass.satopt=true
[ "$RC" -ne 0 ] || fail "satopt must not hide a failing assert (got rc=0)"
grep -q '"code":"assert-refuted"' "$DIAG" || fail "missing assert-refuted diagnostic after satopt: $(cat "$DIAG")"

# ---------------------------------------------------------------------------
# 4. A provably one-hot `unique if` (distinct constant arms): PROVEN, so it
#    compiles clean (no error) and the netlist is emitted. Proven is the only
#    path that may elide/optimize.
# ---------------------------------------------------------------------------
cat >"$W/onehot_ok.prp" <<'EOF'
comb chk(x:U2, a:U8, b:U8) -> (y:U8) {
  mut y = 0
  unique if x == 0 { y = a } elif x == 1 { y = b }
}
EOF
compile_graph onehot_ok
[ "$RC" -eq 0 ] || fail "a provably one-hot unique-if must compile clean (got rc=$RC): $(cat "$DIAG")"
grep -q '"severity":"error"' "$DIAG" && fail "proven one-hot must emit no error: $(cat "$DIAG")"
[ -s "$VOUT" ] || fail "proven one-hot must still emit the netlist"

# ---------------------------------------------------------------------------
# 5. DEFAULT `lhd compile` (default settings) runs formal in `fast` mode: a purely
#    COMBINATIONAL refuted assert is caught (induction is exact for comb logic).
# ---------------------------------------------------------------------------
cat >"$W/comb_ref.prp" <<'EOF'
comb chk(a:U8, b:U8) -> (x:U8) {
  assert(a != b)
  wrap x = a + b
}
EOF
compile_case comb_ref comb_default
[ "$RC" -ne 0 ] || fail "default (fast) compile must catch a combinational refuted assert (got rc=0): $(cat "$DIAG")"
grep -q '"code":"assert-refuted"' "$DIAG" || fail "default fast must record assert-refuted: $(cat "$DIAG")"
[ -s "$VOUT" ] || fail "default fast must CONTINUE and still emit the netlist"

# ---------------------------------------------------------------------------
# 6. `--set compile.formal.mode=none` skips the pass entirely: the same refuted
#    assert compiles clean (the runtime check is still emitted, just unverified).
# ---------------------------------------------------------------------------
compile_case comb_ref comb_none --set compile.formal.mode=none
[ "$RC" -eq 0 ] || fail "mode=none must skip formal and compile clean (got rc=$RC): $(cat "$DIAG")"
grep -q '"code":"assert-refuted"' "$DIAG" && fail "mode=none must NOT run the formal check: $(cat "$DIAG")"
[ -s "$VOUT" ] || fail "mode=none must still emit the netlist"

# ---------------------------------------------------------------------------
# 7. A SEQUENTIAL (flop-cut) refutation: `fast`/induction can only find the
#    counterexample over free register state, which may be unreachable, so it
#    DEFERS to a runtime check; `normal` (BMC-intent) trusts it and fails.
# ---------------------------------------------------------------------------
cat >"$W/seq_ref.prp" <<'EOF'
mod chk(d:U4) -> (q:U4@[1]) {
  reg r:U4:[ordering="old"] = 0
  assert(r != 5)
  r = d
  q = r
}
EOF
compile_case seq_ref seq_fast --top chk
[ "$RC" -eq 0 ] || fail "fast must DEFER a stateful refutation, not fail the build (got rc=$RC): $(cat "$DIAG")"
grep -q '"code":"assert-deferred"' "$DIAG" || fail "fast must warn assert-deferred on a stateful refutation: $(cat "$DIAG")"
[ -s "$VOUT" ] || fail "fast must still emit the netlist on a deferred stateful refutation"

compile_case seq_ref seq_normal --top chk --set compile.formal.mode=normal
[ "$RC" -ne 0 ] || fail "normal must CATCH the stateful refutation (got rc=0): $(cat "$DIAG")"
grep -q '"code":"assert-refuted"' "$DIAG" || fail "normal must record assert-refuted for the stateful refutation: $(cat "$DIAG")"

# ---------------------------------------------------------------------------
# 8. "Not enough top": a refuted assert in a SUBMODULE (instantiated by a parent
#    that constrains its inputs) is a NON-ERROR — reported as a loud DEFERRED
#    warning, never a build failure. The SAME module compiled ALONE (a genuine
#    root / design boundary) DOES fail. (don't mask, but don't false-fail.)
# ---------------------------------------------------------------------------
cat >"$W/hier_ref.prp" <<'EOF'
mod leaf(a:U4) -> (b:U4@[0]) {
  assert(a != 5)
  wrap b = a + 1
}
mod root(c:U4) -> (d:U4@[0]) {
  const s = leaf(a = 3)
  d = s
}
EOF
compile_case hier_ref hier_top --top root --set compile.specialize_modules=false
[ "$RC" -eq 0 ] || fail "a submodule refutation (not enough top) must NOT fail the build (got rc=$RC): $(cat "$DIAG")"
grep -q '"code":"assert-deferred"' "$DIAG" || fail "submodule refutation must emit a deferred warning: $(cat "$DIAG")"
grep -q 'not enough top' "$DIAG" || fail "deferred warning must explain the missing top context: $(cat "$DIAG")"
grep -q '"code":"assert-refuted"' "$DIAG" && fail "a non-top submodule refutation must NOT be a build-failing error: $(cat "$DIAG")"

cat >"$W/leaf_solo.prp" <<'EOF'
mod leaf(a:U4) -> (b:U4@[0]) {
  assert(a != 5)
  wrap b = a + 1
}
EOF
compile_case leaf_solo leaf_solo --top leaf
[ "$RC" -ne 0 ] || fail "the same module compiled ALONE (a real root) must fail on the refuted assert (got rc=0): $(cat "$DIAG")"
grep -q '"code":"assert-refuted"' "$DIAG" || fail "a root refutation must be a build-failing error: $(cat "$DIAG")"

# ---------------------------------------------------------------------------
# 9. on_refute=warn DOWNGRADES even a confirmed (root, combinational) refutation
#    to a loud warning instead of failing the build — the escape hatch when a
#    design is checked without enough top context. (A proven property is always
#    sound; only a 'fail' can be spurious, so only a 'fail' is downgradable.)
# ---------------------------------------------------------------------------
cat >"$W/downgrade_ref.prp" <<'EOF'
comb chk(a:U8, b:U8) -> (x:U8) {
  assert(a != b)
  wrap x = a + b
}
EOF
compile_case downgrade_ref downgrade_warn --set compile.formal.on_refute=warn
[ "$RC" -eq 0 ] || fail "on_refute=warn must downgrade a refutation to a warning (got rc=$RC): $(cat "$DIAG")"
grep -q '"code":"assert-deferred"' "$DIAG" || fail "on_refute=warn must emit a deferred warning: $(cat "$DIAG")"
grep -q 'on_refute=warn' "$DIAG" || fail "the downgrade warning must name the on_refute=warn knob: $(cat "$DIAG")"
grep -q '"severity":"error"' "$DIAG" && fail "on_refute=warn must NOT emit any error: $(cat "$DIAG")"

# ---------------------------------------------------------------------------
# 10. R1 Phase 2 — ANTECEDENT vacuity at the COMPILE tier. R1 made a property
#     inside an `if`/`match` arm lower as `guard implies cond`; a guard that can
#     never be true then proves trivially and its runtime check is elided. That
#     elision is CORRECT (the check could never fire), so this is not a build
#     failure — but the user wrote a check that can never run, and `lhd compile`
#     is the flow they actually run, so it must warn here and not only under
#     `lhd formal verify`.
#
#     The question is asked with `prover.is_false(guard)`, which quantifies over
#     FREE state and inputs. That over-approximates the reachable states, so a
#     Proven answer means the guard is dead in every reachable state too — no
#     false positives, and no dependence on a bound. `live_guard` below is the
#     control: a satisfiable guard must stay silent, or the check is useless.
# ---------------------------------------------------------------------------
cat >"$W/dead_guard.prp" <<'EOF'
comb chk(a:U8) -> (x:U8) {
  x = a
  if a > 200 and a < 100 {
    assert(a == 7, "dead branch")
  }
}
EOF
compile_case dead_guard dead_guard
[ "$RC" -eq 0 ] || fail "a dead guard is a WARNING, not a build failure (got rc=$RC): $(cat "$DIAG")"
grep -q '"code":"formal-vacuous-guard"' "$DIAG" || fail "a dead `if` guard must warn at compile time: $(cat "$DIAG")"
grep -q 'dead branch' "$DIAG" || fail "the vacuity warning must name the assertion: $(cat "$DIAG")"
grep -q '"severity":"error"' "$DIAG" && fail "a dead guard must not error: $(cat "$DIAG")"

cat >"$W/live_guard.prp" <<'EOF'
comb chk2(a:U8) -> (x:U8) {
  x = a
  if a < 4 {
    assert(a < 10, "live branch")
  }
}
EOF
compile_case live_guard live_guard
[ "$RC" -eq 0 ] || fail "a live guarded assert must compile clean (got rc=$RC): $(cat "$DIAG")"
grep -q 'formal-vacuous-guard' "$DIAG" && fail "a SATISFIABLE guard must never be reported vacuous: $(cat "$DIAG")"

# ---------------------------------------------------------------------------
# 11. Review fixes on the compile-tier vacuity diagnostic (2026-07-26).
# ---------------------------------------------------------------------------
# 11a. The dead-code finding has its OWN knob. warn_deferred/warn_assert exist to
#      silence "could not prove" noise; gating vacuity on them made `lhd compile`
#      and `lhd formal verify` disagree about whether the same source is clean.
compile_case dead_guard dead_guard_quiet --set compile.formal.warn_assert=false
grep -q '"code":"formal-vacuous-guard"' "$DIAG" \
  || fail "a dead branch must still be reported when warn_assert silences deferred-assert noise: $(cat "$DIAG")"
compile_case dead_guard dead_guard_off --set compile.formal.warn_vacuous=false
grep -q 'formal-vacuous-guard' "$DIAG" \
  && fail "compile.formal.warn_vacuous=false must silence it: $(cat "$DIAG")"

# 11b. A property inside an INSTANTIATED callee sees the caller's guard through
#      the hidden activation ABI. The property must be implication-guarded in
#      the callee, matching the inlined form, with no former limitation warning.
cat >"$W/gunit.prp" <<'EOF'
pub mod gunit(a:U8) -> (o:U8@[0]) {
  o = a
  assert(a != 0, "callee property")
}
EOF
cat >"$W/gcaller.prp" <<'EOF'
const gunit = import("gunit.gunit")
pub mod gcaller(valid:Bool, a:U8) -> (r:U8@[0]) {
  r = 0
  if valid {
    const u = gunit(a=a)
    r = u.o
  }
}
EOF
compile_case gcaller gcaller
grep -q 'guarded-instance-property' "$DIAG" \
  && fail "the guarded-instance-property limitation should be gone: $(cat "$DIAG")"
grep -q '__valid' "$VOUT" || fail "conditional callee lacks its activation ABI: $(cat "$VOUT")"
grep -q 'assert (' "$VOUT" || fail "callee property disappeared: $(cat "$VOUT")"
grep -Eq '= \(+__valid\)* ==' "$VOUT" \
  || fail "callee property is not implication-guarded by activation: $(cat "$VOUT")"
# Control: an unguarded call still compiles cleanly and binds activation true
# when this same definition is activation-capable elsewhere in the registry.
cat >"$W/gplain.prp" <<'EOF'
const gunit = import("gunit.gunit")
pub mod gplain(a:U8) -> (r:U8@[0]) {
  const u = gunit(a=a)
  r = u.o
}
EOF
compile_case gplain gplain
grep -q 'guarded-instance-property' "$DIAG" \
  && fail "an UNGUARDED instantiation must not warn: $(cat "$DIAG")"

# 11c. A memory declared INSIDE a guarded branch must still get that guard on its
#      write enable. The path condition used to be armed on ENTRY to lower_if
#      from `!mem_map_.empty()`, so a memory declared inside the branch was
#      invisible and `wr_enable` came out as the inner condition alone — the
#      memory was written on cycles the source does not.
cat >"$W/memguard.prp" <<'EOF'
pub mod memguard(c1:Bool, c2:Bool, a:U2, d:U8) -> (o:U8@[0]) {
  o = 0
  if c1 {
    reg m:[4]U8 = (0,0,0,0)
    o = m[a]
    if c2 {
      m[a] = d
    }
  }
}
EOF
compile_case memguard memguard
[ "$RC" -eq 0 ] || fail "memguard must compile: $(cat "$DIAG")"
# The memory carries a reset value, so cgen emits it as an inline reg array
# (`if (<en>) <mem>_data[a] <= d;`) rather than a cgen_memory_* wrapper
# instance (`wr_enable_0(<en>)`); either spelling carries the write enable.
grep -qE "wr_enable_0\((and_[0-9]+|[a-z_0-9]+)\)|if \((and_[0-9]+|[a-z_0-9]+)\) __lhdmem_h[0-9a-f]+_e_data\[" "$VOUT" \
  || fail "no memory write enable emitted: $(cat "$VOUT")"
python3 - "$VOUT" <<'PYEOF' || fail "the OUTER guard c1 was dropped from the memory write enable"
import re, sys
v = open(sys.argv[1]).read()
m = re.search(r"wr_enable_0\((\w+)\)", v) or re.search(r"if \((\w+)\) __lhdmem_h[0-9a-f]+_e_data\[", v)
assert m, "no memory write enable"
sig = m.group(1)
d = re.search(rf"{sig}\s*=\s*([^;]+);", v)
assert d, f"no driver for {sig}: {v}"
expr = d.group(1)
assert "c1" in expr and "c2" in expr, f"write enable {sig} = {expr} must depend on BOTH guards"
PYEOF

echo "PASS: formal FAIL policy (record+continue+emit; proven clean; modes; not-enough-top defers; on_refute downgrade; R1 dead-guard vacuity warning; 2026-07-26 review fixes)"
