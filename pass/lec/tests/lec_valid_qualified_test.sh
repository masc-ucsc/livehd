#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Valid-qualified state correspondence (formal.lec.valid_qualified) and
# valid-qualified top outputs (formal.lec.valid_outputs).
#
# A fluid flop's payload is don't-care while its valid is clear (owner ruling
# 2026-11-30: fflop.v's payload while invalid is don't-care). Two correct
# two-stage fluid pipelines (tech/rtl/fluid/fflop.v instances, collapsed into Fflop
# cells by `lhd pass fflop` and expanded back by lec) that differ ONLY in the
# payload they load for an absent token are not provable by full-equality
# induction: the inductive step starts from equal payloads and the absent-token
# din differs. With the option the step relates a payload cut only where its
# valid cut is set, and the unbounded engine proves. This test pins:
#   1. absent-token payload difference: PROVEN-full with the option (also under
#      the inductive engine alone), only PROVEN-bounded without it, and never
#      PROVEN by the inductive engine alone without it;
#   2. a real datapath bug still REFUTED-cex with the option;
#   3. a payload observable at an output while invalid is a real difference:
#      REFUTED-cex with the option, never PROVEN by induction alone; declaring
#      the output valid-qualified (formal.lec.valid_outputs=out:out_valid, an
#      environment assumption) makes it PROVEN-full, disclosed on the verdict.

set -u

LHD=./bazel-bin/lhd/lhd
if [ ! -x "$LHD" ]; then
  if [ -x ./lhd/lhd ]; then LHD=./lhd/lhd; else
    echo "FAIL: could not find the lhd binary in $(pwd)"; exit 1; fi
fi
FFLOP=tech/rtl/fluid/fflop.v
[ -f "$FFLOP" ] || { echo "FAIL: $FFLOP not found in $(pwd)"; exit 1; }

WORK="${TEST_TMPDIR:-/tmp/lecvq}/lec_valid_qualified"
rm -rf "$WORK"
mkdir -p "$WORK"
fail=0

# gen <name> <stage-1 din> <out> <stage-2 multiplier>
gen() {
  cat >"$WORK/$1.v" <<EOF
module top(input clk, input reset, input [7:0] a, input in_valid, output in_retry,
           output [7:0] out, output out_valid, input out_retry);
  wire [7:0] q1, q2;
  wire       v1, r1;
  wire [7:0] d1 = $2;
  fflop #(.Size(8)) s1(.clk(clk), .reset(reset), .clear(1'b0), .din(d1), .dinValid(in_valid), .dinRetry(in_retry),
                       .q(q1), .qValid(v1), .qRetry(r1));
  wire [7:0] d2 = q1 * 8'd$4;
  fflop #(.Size(8)) s2(.clk(clk), .reset(reset), .clear(1'b0), .din(d2), .dinValid(v1), .dinRetry(r1),
                       .q(q2), .qValid(out_valid), .qRetry(out_retry));
  assign out = $3;
endmodule
EOF
}
gen ref "in_valid ? a + 8'd1 : 8'd0" "out_valid ? q2 : 8'd0" 3  # absent token: payload 0
gen impl "a + 8'd1" "out_valid ? q2 : 8'd0" 3                  # absent token: payload a+1
gen bug "a + 8'd1" "out_valid ? q2 : 8'd0" 5                   # valid token: x5 instead of x3
gen raw "a + 8'd1" "q2" 3                                      # payload visible while invalid

for d in ref impl bug raw; do
  if ! "$LHD" compile verilog --top top --emit-dir "lg:$WORK/$d.lg" --workdir "$WORK/cw_$d" -- "$FFLOP" "$WORK/$d.v" \
    >"$WORK/c_$d.log" 2>&1; then
    echo "FAIL: compile $d"; tail -5 "$WORK/c_$d.log"; exit 1
  fi
  if ! "$LHD" pass fflop --top top "lg:$WORK/$d.lg" --emit-dir "lg:$WORK/$d.ff" >"$WORK/f_$d.log" 2>&1 \
    || ! grep -q "collapsed 2 fluid flop" "$WORK/f_$d.log"; then
    echo "FAIL: lhd pass fflop $d did not collapse both stages"; cat "$WORK/f_$d.log"; exit 1
  fi
done

# run <impl> [--set ...] -> the top `lec:` verdict line
run() {
  local impl=$1 wd
  shift
  wd=$(mktemp -d "$WORK/w.XXXXXX")  # a fresh workdir: no verdict cache shared between runs
  "$LHD" lec --ref "lg:$WORK/ref.ff" --impl "lg:$WORK/$impl.ff" --top top --set formal.effort=proof \
    --set formal.work_budget=20 --set formal.simfail_run=false --workdir "$wd" "$@" 2>&1 | grep -a "^lec: '" | tail -1
}
expect() {  # $1=label $2=line $3=must-match regex [$4=must-also-match regex]
  if echo "$2" | grep -Eq "$3" && { [ -z "${4:-}" ] || echo "$2" | grep -Eq "$4"; }; then
    echo "ok: $1"
  else
    echo "FAIL: $1 -> '$2' (want /$3/ ${4:+and /$4/})"
    fail=1
  fi
}
reject_proven() {  # $1=label $2=line
  if echo "$2" | grep -Eq " (PROVEN-full|PROVEN-bounded\([0-9]+\)|TESTED-sampled\([0-9]+\))( |$)"; then
    echo "FAIL: $1 -> '$2' (a PROVEN here is a false proof)"
    fail=1
  elif [ -z "$2" ]; then
    echo "FAIL: $1 -> no verdict line"
    fail=1
  else
    echo "ok: $1 (not proven)"
  fi
}
VQ="--set formal.lec.valid_qualified=true"
NOVQ="--set formal.lec.valid_qualified=false"

# ---- 1. absent-token payload only ---------------------------------------------
expect "absent-token payload: PROVEN-full with valid_qualified" "$(run impl $VQ)" \
  " PROVEN-full " "valid-qualified state: 4 fluid-flop payload cut"
expect "absent-token payload: PROVEN-full with valid_qualified under ind" "$(run impl $VQ --set formal.engine=ind)" \
  " PROVEN-full "
expect "absent-token payload: only bounded without the option" "$(run impl $NOVQ)" " PROVEN-bounded\([0-9]+\) "
reject_proven "absent-token payload: ind without the option" "$(run impl $NOVQ --set formal.engine=ind)"
expect "absent-token payload: PROVEN-full by default (valid_qualified on)" "$(run impl)" \
  " PROVEN-full " "valid-qualified state: 4 fluid-flop payload cut"

# ---- 2. a real bug --------------------------------------------------------------
expect "datapath bug with valid_qualified" "$(run bug $VQ)" " REFUTED-cex "

# ---- 3. payload observable while invalid ---------------------------------------
expect "payload at an output while invalid with valid_qualified" "$(run raw $VQ)" " REFUTED-cex "
reject_proven "payload at an output while invalid: ind with valid_qualified" "$(run raw $VQ --set formal.engine=ind)"
expect "valid-qualified output (formal.lec.valid_outputs)" \
  "$(run raw $VQ --set formal.lec.valid_outputs=out:out_valid)" " PROVEN-full " \
  "1 output\(s\) compared only while their valid is set \(formal.lec.valid_outputs=out:out_valid\)"

if [ $fail -ne 0 ]; then
  echo "lec_valid_qualified_test: FAIL"
  exit 1
fi
echo "lec_valid_qualified_test: PASS"
