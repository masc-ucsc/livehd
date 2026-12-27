#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Regression for the `formal.work_budget` knob (cvc5 tlimit-per wiring). Three tiny but
# nonlinear-multiplier miters (mul associativity / distributivity / 3-way
# commutativity at 16 bits) make cvc5's bit-blast never return -- without a
# solver time limit `lhd lec` FREEZES forever. With `--set formal.work_budget=N` each
# query must come back promptly as TIMEOUT (a sound degrade, never a false
# PROVEN/REFUTED). A positive control checks the bound does NOT break a normal,
# quickly-solvable proof.
#
# The `& 16'hF0F0` on every product is LOAD-BEARING, not decoration. A BARE
# multiply-rewrite miter is exactly the shape `formal.lec.int_blast=auto` (the
# default since 2026-08-03) discharges in ~0.1s on its second leg by re-solving
# as unbounded integers, so all three cases started coming back PROVEN and this
# test was asserting an obsolete claim. Masking the product buries it under an
# `iand` lazy refinement, where int-blasting lands in undecidable nonlinear
# integer arithmetic: measured UNKNOWN on BOTH legs (int_blast=off and
# int_blast=iand) at formal.work_budget=30, so these are genuinely hard and not
# budget-shaped. Per the standing rule in lec_verdict_policy_test: when a hard
# fixture starts proving, HARDEN THE FIXTURE — never raise the budget, and never
# switch the knob off to keep the old fixture alive (that would stop testing the
# path a user actually gets).
#
# the fixed 1s per-unit min_timeout bounds that second leg: the retry's whole budget is the
# min_timeout floor, so leaving it on the 20s default would add ~20s to every
# case here and crowd the watchdog below.

set -u

LHD=./bazel-bin/lhd/lhd
if [ ! -x "$LHD" ]; then
  if [ -x ./lhd/lhd ]; then LHD=./lhd/lhd; else
    echo "FAIL: could not find the lhd binary in $(pwd)"; exit 1; fi
fi

WORK="${TEST_TMPDIR:-/tmp/lectimeout}"
mkdir -p "$WORK"
fail=0

# --- the three freeze cases (all sides equivalent; cvc5 cannot decide quickly) ---
cat > "$WORK/reassoc_ref.v" <<'EOF'
module foo(input [15:0] a, input [15:0] b, input [15:0] c, output [15:0] z);
  assign z = ((a * b) * c) & 16'hF0F0;
endmodule
EOF
cat > "$WORK/reassoc_impl.v" <<'EOF'
module foo(input [15:0] a, input [15:0] b, input [15:0] c, output [15:0] z);
  assign z = (a * (b * c)) & 16'hF0F0;
endmodule
EOF
cat > "$WORK/distrib_ref.v" <<'EOF'
module foo(input [15:0] a, input [15:0] b, input [15:0] c, output [15:0] z);
  assign z = (a * (b + c)) & 16'hF0F0;
endmodule
EOF
cat > "$WORK/distrib_impl.v" <<'EOF'
module foo(input [15:0] a, input [15:0] b, input [15:0] c, output [15:0] z);
  assign z = (a*b + a*c) & 16'hF0F0;
endmodule
EOF
cat > "$WORK/poly_ref.v" <<'EOF'
module foo(input [15:0] a, input [15:0] b, input [15:0] c, output [15:0] z);
  assign z = (a * b * c) & 16'hF0F0;
endmodule
EOF
cat > "$WORK/poly_impl.v" <<'EOF'
module foo(input [15:0] a, input [15:0] b, input [15:0] c, output [15:0] z);
  assign z = (c * a * b) & 16'hF0F0;
endmodule
EOF
# --- positive control: easy equivalent pair must still PROVE under the bound ---
cat > "$WORK/easy_ref.v" <<'EOF'
module foo(input [15:0] a, input [15:0] b, output [15:0] z);
  assign z = a & b;
endmodule
EOF
cat > "$WORK/easy_impl.v" <<'EOF'
module foo(input [15:0] a, input [15:0] b, output [15:0] z);
  assign z = ~((~a) | (~b));
endmodule
EOF

# run_lec NAME LEC_TIMEOUT_SECS OUTER_KILL_SECS -> sets global OUT/RC/ELAPSED/HUNG.
# Portable watchdog (macOS has no GNU `timeout` on the sandbox PATH): run lhd in
# the background, a sleeper kills it if it overruns the outer bound. RC>=128 with
# ELAPSED>=outer means the watchdog fired -> the solver time limit did NOT work.
run_lec() {  # $1=name $2=formal.work_budget secs $3=outer kill secs
  local name=$1 tmo=$2 outer=$3 start end of pid wd
  of="$WORK/out_$name.txt"
  start=$(date +%s)
  "$LHD" lec --set formal.effort=proof --ref "$WORK/${name}_ref.v" --impl "$WORK/${name}_impl.v" \
         --top foo --set formal.lec.hier=false --set formal.engine=bmc --set formal.lec.decompose=false \
         --set formal.work_budget="$tmo" --workdir "$WORK/w_$name" > "$of" 2>&1 &
  pid=$!
  # POLL in 1s steps and exit as soon as the run is reaped, rather than one
  # `sleep $outer`: killing the watchdog subshell does NOT kill a long sleep it
  # already spawned, and that orphan INHERITS this test's stdout — holding the
  # pipe open so bazel bills the test for the whole watchdog after the work is
  # done. Output to /dev/null so even the <=1s orphan holds nothing.
  ( for ((i = 0; i < outer; i++)); do
      sleep 1
      kill -0 "$pid" 2>/dev/null || exit 0
    done
    kill -9 "$pid" 2>/dev/null ) >/dev/null 2>&1 &
  wd=$!
  wait "$pid"; RC=$?
  kill -9 "$wd" 2>/dev/null; wait "$wd" 2>/dev/null
  end=$(date +%s); ELAPSED=$((end-start))
  OUT=$(cat "$of")
  HUNG=0
  if [ "$RC" -ge 128 ] && [ "$ELAPSED" -ge "$outer" ]; then HUNG=1; fi
}

# --- a racer delayed by the host (load, scheduling) changes NOTHING ---
# Owner rule 2026-12-02: no verdict may depend on elapsed time. The retired race
# deadline killed a racer at a wall time, so the same command answered
# differently on a loaded host. LHD_LEC_RACER_STALL_S makes every racer (or,
# with LHD_LEC_RACER_STALL_ONLY, one racer) sleep before solving -- the
# stand-in for a slow or loaded machine. The final verdict line must be
# BYTE-IDENTICAL with and without the stall (racers are bounded by their work
# budget and the winner is the lowest-index settled racer, never the first to
# finish), and no racer may outlive lhd. Runs in the BACKGROUND, concurrently
# with the hard cases below, to keep the test short.
cat > "$WORK/stall_ref.v" <<'EOF2'
module foo(input clk, input reset, input en, output reg [3:0] q);
  always @(posedge clk) if (reset) q <= 4'd0; else if (en) q <= q + 4'd1;
endmodule
EOF2
cat > "$WORK/stall_impl.v" <<'EOF2'
module foo(input clk, input reset, input en, output reg [3:0] q);
  always @(posedge clk) if (reset) q <= 4'd0; else q <= q + {3'd0, en};
endmodule
EOF2
# A wider product spends the bit-vector work allowance building the multiplier
# instead of searching its clauses. The int-blast retry settles the same
# reassociation, and LHD_LEC_RACER_STALL_ONLY=1 delays only the bmc racer.
cat > "$WORK/ibstall_ref.v" <<'EOF2'
module foo(input clk, input [63:0] a, input [63:0] b, input [63:0] c, output reg [63:0] z);
  always @(posedge clk) z <= (a * b) * c;
endmodule
EOF2
cat > "$WORK/ibstall_impl.v" <<'EOF2'
module foo(input clk, input [63:0] a, input [63:0] b, input [63:0] c, output reg [63:0] z);
  always @(posedge clk) z <= a * (b * c);
endmodule
EOF2
stall_case() {  # NAME TAG [ENV...] -> $WORK/out_<name>_<tag>.txt
  local name=$1 tag=$2
  shift 2
  env "$@" "$LHD" lec --set formal.effort=proof --ref "$WORK/${name}_ref.v" --impl "$WORK/${name}_impl.v" --top foo \
    --set formal.lec.hier=false --set formal.lec.decompose=false --set formal.work_budget=1 \
    --workdir "$WORK/w_${name}_${tag}" > "$WORK/out_${name}_${tag}.txt" 2>&1
  echo $? > "$WORK/rc_${name}_${tag}.txt"
}
(
  stall_case stall plain &
  stall_case stall slow LHD_LEC_RACER_STALL_S=3 &
  stall_case ibstall plain &
  stall_case ibstall slow LHD_LEC_RACER_STALL_ONLY=1 LHD_LEC_RACER_STALL_S=3 &
  wait
) &
stall_bg=$!

# vword: the verdict word of the FINAL top-level `lec: '<top>' <WORD>` line
# (pass/lec/property_types.hpp: PROVEN-full, PROVEN-bounded(n), TIMEOUT-budget,
# REFUTED-cex, REFUTED-unchecked, ...); '' when the run printed none.
vword() {
  grep -aE "^lec: '[^']+' " | grep -oE " (PROVEN-full|PROVEN-bounded\([0-9]+\)|TESTED-sampled\([0-9]+\)|TIMEOUT-(budget|memory)|REFUTED-(cex|interface|unsupported|unchecked|vacuous|unexplained))( |$)" | tail -1 | tr -d ' '
}

# Each hard case: formal.work_budget=1 (250,000 cvc5 resource units), outer watchdog 60s. Must (a) NOT trip the
# watchdog -- proving the bound actually fires -- and (b) report TIMEOUT-<why>
# with exit 0 (a timeout is a warning, not a failure).
for c in reassoc distrib poly; do
  run_lec "$c" 1 60
  v=$(echo "$OUT" | vword)
  if [ "$HUNG" -eq 1 ]; then
    echo "FAIL: $c HUNG past the outer 60s watchdog -> formal.work_budget was NOT honored"; fail=1
  elif [ "${v%%-*}" != "TIMEOUT" ] || [ "$RC" -ne 0 ]; then
    echo "FAIL: $c -> verdict '$v' (want TIMEOUT-*, rc 0); rc=$RC elapsed=${ELAPSED}s"; fail=1
  else
    echo "ok: $c -> $v in ${ELAPSED}s (bounded)"
  fi
done

# Positive control: the bound must not turn an easy proof into a TIMEOUT.
run_lec easy 2 25
v=$(echo "$OUT" | vword)
if [ "$v" != "PROVEN-full" ] || [ "$RC" -ne 0 ]; then
  echo "FAIL: easy control -> verdict '$v' (want PROVEN-full, rc 0); rc=$RC"; fail=1
else
  echo "ok: easy control -> PROVEN-full in ${ELAPSED}s"
fi

wait "$stall_bg"
for name in stall ibstall; do
  lp=$(grep -aE "^lec: '[^']+' " "$WORK/out_${name}_plain.txt" | tail -1)
  ls=$(grep -aE "^lec: '[^']+' " "$WORK/out_${name}_slow.txt" | tail -1)
  rp=$(cat "$WORK/rc_${name}_plain.txt")
  rs=$(cat "$WORK/rc_${name}_slow.txt")
  if [ -z "$lp" ]; then
    echo "FAIL: $name printed no verdict line (rc $rp)"; tail -5 "$WORK/out_${name}_plain.txt"; fail=1
  elif [ "$lp" != "$ls" ] || [ "$rp" != "$rs" ]; then
    echo "FAIL: $name answered differently when a racer was delayed (load-dependent verdict):"
    echo "  plain (rc $rp): $lp"
    echo "  slow  (rc $rs): $ls"
    fail=1
  elif echo "$lp" | grep -q "REFUTED"; then
    echo "FAIL: $name -> REFUTED on an equivalent pair: $lp"; fail=1
  elif pgrep -f "$WORK/w_${name}_" >/dev/null 2>&1; then
    echo "FAIL: a racer of $name outlived lhd lec (orphan process still running)"; fail=1
  else
    echo "ok: $name -> identical verdict with and without a delayed racer: $(echo "$lp" | vword)"
  fi
done

if [ $fail -ne 0 ]; then echo "lec_timeout_test: FAILED"; exit 1; fi
echo "lec_timeout_test: PASSED"
exit 0
