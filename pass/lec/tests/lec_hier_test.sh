#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Contract for the bottom-up hierarchical LEC driver (formal.lec.hier=true):
# topo-order the module-def DAG, LEC each def leaves-first under the auto
# portfolio, and force-black-box a parent's already-PROVEN child instances
# (collapse), while a child left UNKNOWN stays FLATTENED into its parent (the
# CEGAR / un-black-box fallback). A REFUTED child instead fails the run fast —
# its parents are skipped and its counterexample is the verdict, since only a
# proven child collapses and a parent over known-bad logic would grind out a
# whole-design flat miter (formal.lec.hier_refute=escalate opts back into flattening it).
# Each def emits a per-block progress
# line; the TOP def's verdict drives the exit code.

set -u
LHD=./bazel-bin/lhd/lhd
if [ ! -x "$LHD" ]; then
  if [ -x ./lhd/lhd ]; then LHD=./lhd/lhd; else
    echo "FAIL: could not find the lhd binary in $(pwd)"; exit 1; fi
fi
WORK="${TEST_TMPDIR:-/tmp/lechier}"; mkdir -p "$WORK"; fail=0

# 3-level design: top -> mid -> leaf (combinational).
cat > "$WORK/d3.v" <<'EOF'
module leaf(input [7:0] a, input [7:0] b, output [7:0] y); assign y = a & b; endmodule
module mid (input [7:0] a, input [7:0] b, output [7:0] z); wire [7:0] t; leaf u(.a(a),.b(b),.y(t)); assign z = t ^ 8'hFF; endmodule
module top (input [7:0] p, input [7:0] q, output [7:0] o); mid m(.a(p),.b(q),.z(o)); endmodule
EOF
# a 2nd build whose LEAF differs internally (a|b) -> leaf unprovable, must flatten.
cat > "$WORK/d3_or.v" <<'EOF'
module leaf(input [7:0] a, input [7:0] b, output [7:0] y); assign y = a | b; endmodule
module mid (input [7:0] a, input [7:0] b, output [7:0] z); wire [7:0] t; leaf u(.a(a),.b(b),.y(t)); assign z = t ^ 8'hFF; endmodule
module top (input [7:0] p, input [7:0] q, output [7:0] o); mid m(.a(p),.b(q),.z(o)); endmodule
EOF
"$LHD" compile "$WORK/d3.v"    --top top --emit-dir "lg:$WORK/lib3"    --workdir "$WORK/c1" >/dev/null 2>&1
"$LHD" compile "$WORK/d3_or.v" --top top --emit-dir "lg:$WORK/lib3_or" --workdir "$WORK/c2" >/dev/null 2>&1

H() {  # $1=label ; $2..=lhd lec args ; sets RC/OUT
  # semdiff=none: this test validates the hierarchical SOLVER + child-collapse path,
  # so the structurally-identical self-lec must reach the solver (not be skipped by
  # the default semdiff=structural pre-check — that path is covered by lec_semdiff_test).
  OUT=$("$LHD" lec --set formal.effort=proof "${@:2}" --top top  --set formal.lec.semdiff=none --workdir "$WORK/w_$1" 2>&1); RC=$?
}

# 1) self-lec: every def proves leaves-first; mid collapses leaf, top collapses mid.
H self --impl "lg:$WORK/lib3" --ref "lg:$WORK/lib3"
if [ "$RC" -ne 0 ]; then echo "FAIL: hier self rc=$RC (want 0)"; fail=1
elif ! echo "$OUT" | grep -q "lec\[hier\]: 'leaf' PROVEN"; then echo "FAIL: leaf not proven first"; fail=1
elif ! echo "$OUT" | grep -q "lec\[hier\]: 'mid' PROVEN (1 child collapse"; then echo "FAIL: mid did not collapse its proven leaf"; fail=1
elif ! echo "$OUT" | grep -q "lec\[hier\]: 'top' PROVEN (1 child collapse"; then echo "FAIL: top did not collapse its proven mid"; fail=1
elif ! echo "$OUT" | grep -q "3/3 def(s) proven"; then echo "FAIL: not all defs proven"; fail=1
else echo "ok: hierarchical self-lec proves leaves-first, collapsing proven children"; fi

# 2) A REFUTED leaf (a&b vs a|b) ESCALATES by default: a module boundary is not
#    part of the specification — functionality can legitimately move across it
#    between the two front-ends — so a block-boundary counterexample is NOT a
#    disproof of the design. The refuting leaf is inlined into `mid` (its proven
#    siblings, if any, stay boxed) and `mid` is proven in context. Here the
#    difference is real, so mid/top still refute; what is pinned is that the
#    parents were ATTEMPTED rather than skipped on the child's say-so.
#    (confirm_sample=false: a sampled trace of the top would answer first, see
#    lec_confirm_sample_test.)
H cegar --impl "lg:$WORK/lib3" --ref "lg:$WORK/lib3_or" --set formal.lec.confirm_sample=false
if [ "$RC" -ne 10 ]; then echo "FAIL: hier refuted-leaf rc=$RC (want 10: a REFUTED-cex run)"; fail=1
elif ! echo "$OUT" | grep -q "^lec: .* REFUTED-cex"; then echo "FAIL: hier refuted-leaf run is not REFUTED-cex"; fail=1
elif ! echo "$OUT" | grep -q "lec\[hier\]: 'leaf' REFUTED"; then echo "FAIL: leaf-diff not refuted"; fail=1
elif echo "$OUT" | grep -q "SKIPPED (child"; then
  echo "FAIL: default must ESCALATE, not skip a parent over its refuted child"; fail=1
elif ! echo "$OUT" | grep -q "lec\[hier\]: 'mid' REFUTED (0 child collapse"; then
  echo "FAIL: default did not inline the refuted leaf into mid"; fail=1
else echo "ok: a REFUTED child is inlined into its caller (escalate is the default)"; fi

# 2a) formal.lec.hier_refute=fail is the DEBUG mode: it stops at the first
#     differing block and reports that block. It forbade the escalation that
#     would confirm the block-boundary CEX at the top, so the run is
#     REFUTED-unchecked (exit 7), never REFUTED-cex. It must still work, and it
#     must say loudly that it is a debug aid.
H ff --impl "lg:$WORK/lib3" --ref "lg:$WORK/lib3_or" --set formal.lec.hier_refute=fail
if [ "$RC" -ne 7 ]; then echo "FAIL: hier_refute=fail rc=$RC (want 7: REFUTED-unchecked)"; fail=1
elif ! echo "$OUT" | grep -q "^lec: .* REFUTED-unchecked"; then echo "FAIL: hier_refute=fail run is not REFUTED-unchecked"; fail=1
elif ! echo "$OUT" | grep -q "lec\[hier\]: 'mid' SKIPPED (child 'leaf' REFUTED"; then
  echo "FAIL: hier_refute=fail did not skip mid over its REFUTED leaf"; fail=1
elif ! echo "$OUT" | grep -q "hierarchical: block 'leaf' REFUTED"; then
  echo "FAIL: run verdict does not name the refuted block"; fail=1
elif ! echo "$OUT" | grep -qi "hier-refute-fail-mode"; then
  echo "FAIL: the debug mode did not announce itself"; fail=1
else echo "ok: hier_refute=fail still fails fast, and warns that it is a debug mode"; fi

# 2b) formal.lec.hier_refute=escalate restores the CEGAR flatten: the refuted leaf is not
#     collapsed but FLATTENED into mid, so mid/top refute IN CONTEXT (the mode that
#     can still prove a top equivalent over a differing child). The run must fail
#     either way — a refuted block never exits 0 just because the top was inconclusive.
H esc --impl "lg:$WORK/lib3" --ref "lg:$WORK/lib3_or" --set formal.lec.confirm_sample=false
if [ "$RC" -ne 10 ]; then echo "FAIL: hier escalate rc=$RC (want 10: REFUTED-cex)"; fail=1
elif ! echo "$OUT" | grep -q "^lec: .* REFUTED-cex"; then echo "FAIL: hier escalate run is not REFUTED-cex"; fail=1
elif ! echo "$OUT" | grep -q "lec\[hier\]: 'mid' REFUTED (0 child collapse"; then
  echo "FAIL: escalate did not FLATTEN the unproven leaf into mid (CEGAR)"; fail=1
else echo "ok: formal.lec.hier_refute=escalate flattens the refuted child into its parent"; fi

# 2c) An unknown formal.lec.hier_refute value is a usage error, not a silent default.
H bogus --impl "lg:$WORK/lib3" --ref "lg:$WORK/lib3" --set formal.lec.hier_refute=maybe
if [ "$RC" -eq 0 ]; then echo "FAIL: formal.lec.hier_refute=maybe accepted"; fail=1
elif ! echo "$OUT" | grep -q "formal.lec.hier_refute expects fail|escalate"; then
  echo "FAIL: bad formal.lec.hier_refute value not reported as a usage error"; fail=1
else echo "ok: formal.lec.hier_refute rejects an unknown value"; fi

# 3) Independent ready leaves exercise the Taskflow DAG. Parallel completion
# order may differ, but the definition/verdict set must match jobs=1 exactly.
cat > "$WORK/fan.v" <<'EOF'
module la(input [7:0] a, output [7:0] y); assign y = a ^ 8'h11; endmodule
module lb(input [7:0] a, output [7:0] y); assign y = a + 8'h22; endmodule
module lc(input [7:0] a, output [7:0] y); assign y = a & 8'h33; endmodule
module ld(input [7:0] a, output [7:0] y); assign y = a | 8'h44; endmodule
module fan(input [7:0] a, output [7:0] y);
  wire [7:0] ya, yb, yc, yd;
  la a0(.a(a),.y(ya)); lb b0(.a(a),.y(yb)); lc c0(.a(a),.y(yc)); ld d0(.a(a),.y(yd));
  assign y = ya ^ yb ^ yc ^ yd;
endmodule
EOF
"$LHD" compile "$WORK/fan.v" --top fan --emit-dir "lg:$WORK/fanlib" --workdir "$WORK/cfan" >/dev/null 2>&1
for jobs in 1 4; do
  jobs_args=()
  [ "$jobs" = "4" ] || jobs_args=(--set "lhd.jobs=$jobs")
  "$LHD" lec --set formal.effort=proof --impl "lg:$WORK/fanlib" --ref "lg:$WORK/fanlib" --top fan \
     --set formal.lec.semdiff=none ${jobs_args[@]+"${jobs_args[@]}"} \
    --set lhd.incremental=false --workdir "$WORK/w_fan_$jobs" >"$WORK/fan_$jobs.out" 2>&1
  if [ $? -ne 0 ]; then echo "FAIL: fan hierarchy jobs=$jobs failed"; fail=1; fi
  grep "lec\[hier\]: '.*' .*child collapse" "$WORK/fan_$jobs.out" | sort >"$WORK/fan_$jobs.set"
done
if ! cmp -s "$WORK/fan_1.set" "$WORK/fan_4.set"; then
  echo "FAIL: parallel hierarchy verdict set differs from sequential"
  diff -u "$WORK/fan_1.set" "$WORK/fan_4.set" || true
  fail=1
else
  echo "ok: lhd.jobs=4 matches jobs=1 across independent ready leaves"
fi

if [ $fail -ne 0 ]; then echo "lec_hier_test: FAILED"; exit 1; fi
echo "lec_hier_test: PASSED"; exit 0
