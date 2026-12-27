#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# A known timeout whose state was paired by the tier-2 signature pass (renamed
# registers). The ledger key holds those pairs, so a warm run had to run the
# whole pass again just to find out that there is nothing to solve (50 s per
# closure on BoomTile). formal_cache.json now records what the pass produced.
#
#   1. cold: the pass runs, the def times out
#   2. warm: skipped without the pass
#   3. a larger budget: the pass and the attempt run again
#   4. a real difference in the same work directory: attempted, never skipped
#   5. a record with other pairs is not believed: the pass runs again
#   6. a proof stored under the pairs is found through the record alone, and a
#      real difference is still REFUTED next to it

set -u
LHD=./bazel-bin/lhd/lhd
if [ ! -x "$LHD" ]; then
  if [ -x ./lhd/lhd ]; then LHD=./lhd/lhd; else
    echo "FAIL: could not find the lhd binary in $(pwd)"; exit 1; fi
fi
W="${TEST_TMPDIR:-/tmp/lec_pairing_replay_$$}"; mkdir -p "$W"; fail=0

# $1 = name, $2 = register name, $3 = product, $4 = last stage. The masked
# product reassociation is equivalent and far beyond these budgets (see
# lec_budget_test.sh); the renamed input stage is what the signature pass pairs.
gen() {
  cat > "$W/$1.v" <<EOF
module inv(input [15:0] a, output [15:0] z);
  assign z = ~a;
endmodule
module top(input clk, input [15:0] a, input [15:0] b, input [15:0] c, output [15:0] q, output [15:0] r);
  reg [15:0] $2;
  reg [15:0] $2_d;
  wire [15:0] z;
  inv u(.a($2_d), .z(z));
  always @(posedge clk) begin
    $2   <= a;
    $2_d <= $2;
  end
  assign q = ($3) & 16'hF0F0;
  assign r = $4;
endmodule
EOF
  "$LHD" compile "$W/$1.v" --top top --emit-dir "lg:$W/$1" --workdir "$W/c_$1" > "$W/$1.log" 2>&1 || {
    echo "FAIL: compile $1"; tail -3 "$W/$1.log"; exit 1; }
}
gen ref stage '(stage_d*b)*c' z
gen impl pipe 'pipe_d*(b*c)' z
gen bad pipe 'pipe_d*(b*c)' "z ^ 16'h1"
gen easy_ref stage 'stage_d*b' z
gen easy_impl pipe 'b*pipe_d' z
gen easy_bad pipe 'b*pipe_d' "z ^ 16'h1"

run() {  # $1 = work directory, $2 = ref, $3 = impl, $4 = formal.work_budget, $5 = engine; sets OUT
  OUT=$("$LHD" --set lhd.jobs=1 lec --ref "lg:$W/$2" --impl "lg:$W/$3" --top top --workdir "$W/$1" --set formal.effort=proof \
    --set formal.engine=${5:-ind} --set formal.simfail_run=false --set formal.work_budget=$4 2>&1)
}
want() {  # $1 = text, $2 = yes|no the output must have $3
  local got=no
  echo "$OUT" | grep -qE "$3" && got=yes
  if [ $got = "$2" ]; then echo "ok: $1"; else echo "FAIL: $1"; echo "$OUT" | grep "^lec" | tail -6; fail=1; fi
}
PASS_RAN="'top' tier-2 state pairing: [0-9]+ uncertain pair"
SKIPPED="'top' TIMEOUT-budget \(skipped: known timeout"
TIMEOUT="^lec: '[^']*top' TIMEOUT-budget"

run wd ref impl 2
want "cold run pairs the renamed registers" yes "$PASS_RAN"
want "cold run times out" yes "$TIMEOUT"
want "cold run is an attempt" no "$SKIPPED"
run wd ref impl 2
want "warm run is skipped" yes "$SKIPPED"
want "warm run still reports the timeout" yes "$TIMEOUT"
want "warm run does not pair again" no "$PASS_RAN"

cp -r "$W/wd" "$W/wd_bad"; cp -r "$W/wd" "$W/wd_pairs"
run wd ref impl 4
want "a larger budget is a new attempt" no "$SKIPPED"
want "a new attempt pairs again" yes "$PASS_RAN"

run wd_bad ref bad 2
want "a real difference is not skipped" no "$SKIPPED"
want "a real difference is not proven" no "^lec: '[^']*top' PROVEN"

# Only the record is changed, not the ledger's own key.
sed -i -E '/"state_pairings"/,/^  \}/ s/"pipe_d"/"pipe"/' "$W/wd_pairs/formal_cache.json"
run wd_pairs ref impl 2
want "a record with other pairs settles nothing" yes "$PASS_RAN"
want "the ledger is then found with the fresh pairs" yes "$SKIPPED"

run wd_easy easy_ref easy_impl 20 auto
want "the easy pair is proven" yes "^lec: '[^']*top' PROVEN-full"
sed -i -E '/"pair_hints"/,/^  \}/ s/"top"/"gone"/' "$W/wd_easy/formal_cache.json"
run wd_easy easy_ref easy_impl 20 auto
want "its proof is found without the hint" yes "'top' PROVEN-full \(cache\)"
want "and without pairing again" no "$PASS_RAN"
run wd_easy easy_ref easy_bad 20 auto
want "a real difference does not reuse that proof" yes "^lec: '[^']*top' REFUTED"
exit $fail
