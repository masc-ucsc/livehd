#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# A warm `lhd lec --workdir` run may never report a stronger verdict than a run
# without a cache. Each case proves a design, changes something its nodes and
# their connections do not show, and compares the warm verdict with a run that
# has no cache:
#   1 clocks     the parents drive two clock ports from one net, then from two
#   2 one run    two equal definitions, only one of them with tied clocks
#   3 cone       a cut proven through its memory reads, then other read addresses
#   4 assume     the same bodies with other assumes active
#   5 bounded    a shallow flat pass against a child that refutes
#   6 bottom_up  a child proven only to a depth bounds its parents
#   7 signs      the declared sign of a register, a memory, an instance output
#   8 ports      the declared ports of a module without a body
#   9 async      a memory reset that acts without a clock edge
#  10 budget     a deeper look the budget cut short, then a larger budget
# Every case also checks that the unchanged design still replays.

set -u
LHD="${LHD:-./bazel-bin/lhd/lhd}"
[ -x "$LHD" ] || LHD=./lhd/lhd
[ -x "$LHD" ] || { echo "FAIL: lhd binary not found" >&2; exit 3; }
W="${TEST_TMPDIR:-/tmp/lec_cache_context_$$}"
rm -rf "$W"; mkdir -p "$W"
fail=0
bad() { echo "FAIL: $*"; fail=1; }

C() {  # <name> [compile options; after `--`, slang's]: $W/<name>.v or .prp -> $W/<name>
  local n=$1 src; shift
  src="$W/$n.v"; [ -f "$src" ] || src="$W/$n.prp"
  "$LHD" compile "$src" --top top --emit-dir "lg:$W/$n" --workdir "$W/$n.cw" "$@" >"$W/$n.log" 2>&1 || { cat "$W/$n.log"; bad "compile $n"; }
}
L() {  # <workdir> <ref> <impl> [lec options]: sets RC, OUT, V (the run's verdict)
  local wd=$1 ref=$2 impl=$3; shift 3
  OUT=$("$LHD" lec --set formal.effort=proof --set formal.simfail_run=false --set lhd.jobs=1 --ref "lg:$W/$ref" --impl "lg:$W/$impl" --top top \
    --workdir "$W/$wd" "$@" 2>&1); RC=$?
  V=$(echo "$OUT" | sed -nE "s/^lec: '[^']*' ([A-Za-z]+-[a-z]+(\([0-9]+\))?).*/\1/p" | tail -1)
}
same_as_cold() {  # <what> <workdir> <ref> <impl> [options]: the warm verdict is the one of a run without a cache
  local what=$1 wd=$2; shift 2
  L "$wd" "$@"; local warm=$V warm_rc=$RC warm_out=$OUT
  L "$wd.none" "$@" --set lhd.incremental=false
  if [ "$warm" != "$V" ] || [ "$warm_rc" -ne "$RC" ]; then
    bad "$what: warm $warm (rc $warm_rc), without a cache $V (rc $RC)"; echo "$warm_out" | grep "^lec"
  else
    echo "ok: $what: $V warm and without a cache"
  fi
  OUT=$warm_out
}

part="${1:-all}"
case "$part" in all|clocks|design|budget) ;; *) echo "unknown group: $part" >&2; exit 1 ;; esac
if [[ "$part" == all || "$part" == clocks ]]; then
# ---- 1. the clocks the parents drive in -------------------------------------
# One side clocks a register from `ca`, the other from `cb`: equal exactly while
# the parent ties them. All three leaves need the phase schedule.
edge() { echo "module leaf(input ca, input cb, input rst, input [7:0] d, output reg [7:0] q); reg [7:0] r;
  always @(posedge ca) if (rst) r <= 0; else r <= d;
  always @(negedge $1) if (rst) q <= 0; else q <= r + 8'd3;
endmodule"; }
latch() { echo "module leaf(input ca, input cb, input rst, input [7:0] d, output reg [7:0] q); reg [7:0] r;
  always_latch if (!$1) r = d;
  always @(posedge $1) if (rst) q <= 0; else q <= r + 8'd3;
endmodule"; }
gate() { echo "module leaf(input ca, input cb, input rst, input [7:0] d, output reg [7:0] q); reg en; wire g;
  always_latch if (!$1) en = d[0];
  assign g = $1 & en;
  always @(posedge g) q <= d + 8'd3;
endmodule"; }
clocked_top() { echo "module top(input c1, input c2, input rst, input [7:0] d, output [7:0] q);
  leaf u(.ca(c1), .cb($1), .rst(rst), .d($2), .q(q));
endmodule"; }
for leaf in edge latch gate; do
  for port in ca cb; do
    { $leaf $port; clocked_top c1 d; } >"$W/${leaf}_${port}_tied.v"
    { $leaf $port; clocked_top c2 d; } >"$W/${leaf}_${port}_split.v"
    { $leaf $port; clocked_top c1 "{d[0], d[7:1]}"; } >"$W/${leaf}_${port}_data.v"
    for m in tied split data; do C "${leaf}_${port}_$m"; done
  done
  for sides in "ca cb" "cb ca"; do
    read -r r i <<<"$sides"
    wd="clk_${leaf}_$r"
    L "$wd" "${leaf}_${r}_tied" "${leaf}_${i}_tied"
    [ "$V" = PROVEN-full ] || { echo "$OUT"; bad "$leaf $r/$i: tied clocks gave '$V', not a proof"; }
    L "$wd" "${leaf}_${r}_tied" "${leaf}_${i}_tied"
    echo "$OUT" | grep -q "(2 via cache, 0 via semdiff, 0 via solver)" || { echo "$OUT"; bad "$leaf $r/$i: the unchanged design did not replay"; }
    L "$wd" "${leaf}_${r}_data" "${leaf}_${i}_data"
    echo "$OUT" | grep -q "^lec\[hier\]: 'leaf' PROVEN-full (cache)" || { echo "$OUT"; bad "$leaf $r/$i: a data edit of the parent lost the leaf's verdict"; }
    same_as_cold "$leaf leaf, ref on $r, impl on $i, clocks split" "$wd" "${leaf}_${r}_split" "${leaf}_${i}_split"
    [ "$RC" -ne 0 ] || bad "$leaf $r/$i: two independent clocks passed"
  done
done

# ---- 2. two equal definitions in one run ------------------------------------
# One job proves aleaf (tied) first; its verdict does not hold for bleaf (split).
for port in ca cb; do
  { edge $port | sed 's/module leaf/module aleaf/'; edge $port | sed 's/module leaf/module bleaf/'
    echo "module top(input c1, input c2, input rst, input [7:0] d, output [7:0] q, output [7:0] p);
  aleaf u(.ca(c1), .cb(c1), .rst(rst), .d(d), .q(q));
  bleaf v(.ca(c1), .cb(c2), .rst(rst), .d(d), .q(p));
endmodule"; } >"$W/twins_$port.v"
  C "twins_$port"
done
same_as_cold "twin definitions, one with tied clocks" twins twins_ca twins_cb

fi

if [[ "$part" == all || "$part" == design ]]; then
# ---- 3. a cut proven through its memory reads --------------------------------
# `mem[x] ^ mem[y]` cancels while x == y. The cut alone says nothing about the
# two addresses, so its proof may not enter the cone cache.
reads() { echo "module top(input clk, input we, input [2:0] wa, input [7:0] wf, input [2:0] a, input [2:0] b, input [2:0] c, output [7:0] q);
  reg [7:0] mem[0:7]; wire [2:0] x; wire [2:0] y;
  always @(posedge clk) if (we) mem[wa] <= wf;
  assign x = a ^ b; assign y = (a | b) & ~(a & $1);
  assign q = (mem[x] ^ mem[y]) + {5'd0, c};
endmodule"; }
reads b >"$W/reads_same.v"; reads c >"$W/reads_other.v"
echo "module top(input clk, input we, input [2:0] wa, input [7:0] wf, input [2:0] a, input [2:0] b, input [2:0] c, output [7:0] q);
  assign q = {5'd0, c};
endmodule" >"$W/reads_none.v"
C reads_same; C reads_other; C reads_none
for order in "reads_same reads_none reads_other reads_none" "reads_none reads_same reads_none reads_other"; do
  read -r r1 i1 r2 i2 <<<"$order"
  L "cone_$r1" "$r1" "$i1"
  [ "$V" = PROVEN-full ] || { echo "$OUT"; bad "equal read addresses gave '$V', not a proof"; }
  same_as_cold "cut over two memory reads ($r2 against $i2)" "cone_$r1" "$r2" "$i2"
  [ "$V" = REFUTED-cex ] || bad "different read addresses gave '$V', not REFUTED-cex"
done

# ---- 4. which assumes are active ---------------------------------------------
# pass.formal stamps an assume it accepts; the body stays the same. The two runs
# hold one active assume each: a < 4 (`a & 3` is `a`), then a < 8 (it is not).
kid() { echo "comb kid(a:U8) -> (o:U8) {
  assume(a < $1)
  o = $2
}
pub comb top(a:U8) -> (o:U8) {
  o = kid(a=a)
}"; }
kid 4 a >"$W/ref.prp"; kid 8 "a & 3" >"$W/impl.prp"
for s in ref impl; do  # one source, so nothing but the stamp differs
  C "$s" --set compile.formal.assume_check=false; mv "$W/$s" "$W/${s}_active"
  C "$s" --set compile.formal.mode=none; mv "$W/$s" "$W/${s}_idle"
done
L assume ref_active impl_idle --set formal.assume_check=false
[ "$V" = PROVEN-full ] || { echo "$OUT"; bad "under a < 4 the kid gave '$V', not a proof"; }
L assume ref_active impl_idle --set formal.assume_check=false
echo "$OUT" | grep -q "(2 via cache, 0 via semdiff, 0 via solver)" || { echo "$OUT"; bad "the unchanged assume did not replay"; }
same_as_cold "another assume active" assume ref_idle impl_active --set formal.assume_check=false
[ "$V" = REFUTED-cex ] || bad "under a < 8 the kid gave '$V', not REFUTED-cex"

# ---- 5 and 6. proofs to a depth ----------------------------------------------
# The tap differs for one input; the pipeline hides it from a shallow flat pass.
pipe() { echo "module tap(input clk, input rst, input [7:0] d, output reg [7:0] q);
  always @(posedge clk) if (rst) q <= 0; else q <= d + $2;
endmodule
module mid(input clk, input rst, input [7:0] d, output [7:0] y); wire [7:0] t; reg [7:0] p[0:$1]; integer i;
  tap u(.clk(clk), .rst(rst), .d(d), .q(t));
  always @(posedge clk) if (rst) begin for (i = 0; i <= $1; i = i + 1) p[i] <= 0; end
    else begin p[0] <= t; for (i = 1; i <= $1; i = i + 1) p[i] <= p[i-1]; end
  assign y = p[$1];
endmodule
module top(input clk, input rst, input [7:0] d, output [7:0] y);
  mid m(.clk(clk), .rst(rst), .d(d), .y(y));
endmodule"; }
for depth in 4 7; do
  pipe $depth "8'd3" >"$W/pipe_ref$depth.v"; pipe $depth "((d == 8'd77) ? 8'd4 : 8'd3)" >"$W/pipe_impl$depth.v"
  C "pipe_ref$depth"; C "pipe_impl$depth"
done
L flat pipe_ref4 pipe_impl4 --set formal.lec.hier=false
[[ "$V" == PROVEN-bounded* ]] || { echo "$OUT"; bad "the shallow flat pass gave '$V', not a bounded proof"; }
same_as_cold "a hierarchical run after a flat one" flat pipe_ref4 pipe_impl4
[ "$V" = REFUTED-cex ] || bad "the broken tap gave '$V', not REFUTED-cex"
for pass in cold warm; do
  L deep pipe_ref7 pipe_impl7 --set formal.lec.hier_order=bottom_up
  [[ "$V" == PROVEN-bounded* ]] || { echo "$OUT"; bad "bottom_up ($pass) gave '$V' over a bounded child"; }
done

# ---- 7. signs ----------------------------------------------------------------
# A read into a wider value extends by the sign of what drives it. That sign is
# on the pin: no node and no connection differs, so the run without a cache is
# part of the check (the structural comparison used to call the pair identical).
extend() {  # <kind> <signed or nothing>
  case $1 in
    reg) echo "module top(input clk, input signed [3:0] d, output signed [7:0] y);
  reg $2 [3:0] r; always @(posedge clk) r <= d;
  assign y = r;
endmodule" ;;
    mem) echo "module top(input clk, input we, input [2:0] a, input signed [3:0] d, output signed [7:0] y);
  reg $2 [3:0] m[0:7]; always @(posedge clk) if (we) m[a] <= d;
  assign y = m[a];
endmodule" ;;
    box) echo "module kid(input signed [3:0] d, output $2 [3:0] q); assign q = d ^ 4'd5; endmodule
module top(input signed [3:0] d, output signed [7:0] y); wire $2 [3:0] r;
  kid k(.d(d), .q(r));
  assign y = r;
endmodule" ;;
  esac; }
for kind in reg mem box; do
  extend $kind "" >"$W/${kind}_u.v"; extend $kind signed >"$W/${kind}_s.v"
  C "${kind}_u"; C "${kind}_s"
  for semdiff in structural none; do
    wd="sign_${kind}_$semdiff"
    for side in u s; do
      L "$wd" "${kind}_$side" "${kind}_$side" --set formal.lec.semdiff=$semdiff
      [ "$V" = PROVEN-full ] || { echo "$OUT"; bad "$kind: equal signs gave '$V', not a proof"; }
    done
    for sides in "u s" "s u"; do
      read -r r i <<<"$sides"
      same_as_cold "$kind, ref $r against impl $i, semdiff=$semdiff" "$wd" "${kind}_$r" "${kind}_$i" --set formal.lec.semdiff=$semdiff
      [ "$V" = REFUTED-cex ] || bad "$kind: a sign extension against a zero extension gave '$V', not REFUTED-cex"
    done
  done
done

# ---- 8. a module without a body ------------------------------------------------
# `x >= 8` is `x[3]` while the black box's second output has four bits.
boxed() { echo "module top(input [7:0] a, output y, output [7:0] z); wire [7:0] m; wire [$1:0] x;
  bb u(.in(a), .out1(m), .out2(x));
  assign z = m; assign y = $2;
endmodule"; }
for msb in 3 7; do
  boxed $msb "x[3]" >"$W/bb_ref$msb.v"; boxed $msb "x >= 8" >"$W/bb_impl$msb.v"
  for s in ref impl; do C "bb_$s$msb" -- --ignore-unknown-modules; done
done
L bb bb_ref3 bb_impl3
[ "$V" = PROVEN-full ] || { echo "$OUT"; bad "a four bit black box output gave '$V', not a proof"; }
L bb bb_ref3 bb_impl3
echo "$OUT" | grep -q "(1 via cache, 0 via semdiff, 0 via solver)" || { echo "$OUT"; bad "the unchanged black box did not replay"; }
same_as_cold "a wider black box output" bb bb_ref7 bb_impl7
[ "$V" = REFUTED-cex ] || bad "an eight bit black box output gave '$V', not REFUTED-cex"

# ---- 9. an asynchronous memory reset -------------------------------------------
# With a second clock in the module, a synchronous reset waits for the memory's edge.
clear() { echo "pub mod top(ck1:Clock, ck2:Clock, rst:U1, we:U1, wa:U2, d:U4, ra:U2) -> (q:U4@[], z:U4@[]) {
  reg m:[4]U4:[clock_pin=ck1, reset_pin=rst, $1ordering=\"old\"] = 5
  reg r:U4:[clock_pin=ck2] = 0
  q = m[ra]
  z = r
  r = d
  if we == 1 { m[wa] = d }
}"; }
clear "" >"$W/clear_sync.prp"; clear "async=true, " >"$W/clear_async.prp"
C clear_sync; C clear_async
for kind in sync async; do
  L clear clear_$kind clear_$kind
  [ "$V" = PROVEN-full ] || { echo "$OUT"; bad "two $kind resets gave '$V', not a proof"; }
done
same_as_cold "a synchronous against an asynchronous memory reset" clear clear_sync clear_async
[ "$V" != PROVEN-full ] || bad "a synchronous and an asynchronous memory reset were proven equal"

fi

if [[ "$part" == all || "$part" == budget ]]; then
# ---- 10. a larger budget -------------------------------------------------------
# The tap differs when `en`, which its parent never sets, or when a * b is a
# product of two primes, which takes work to find. The parent answers the tap's
# counterexample with a deeper look: cut short under the small budget, REFUTED
# with the default one.
primes() { echo "module tap(input clk, input rst, input en, input [10:0] a, input [10:0] b, input [7:0] d, output reg [7:0] q);
  wire [21:0] m; assign m = a * b;
  always @(posedge clk) if (rst) q <= 0; else q <= d + ((en $1 (m == 22'd4007779)) ? 8'd4 : 8'd3);
endmodule
module mid(input clk, input rst, input [10:0] a, input [10:0] b, input [7:0] d, output [7:0] y); wire [7:0] t; reg [7:0] p[0:4]; integer i;
  tap u(.clk(clk), .rst(rst), .en((a < b) & (b < a)), .a(a), .b(b), .d(d), .q(t));
  always @(posedge clk) if (rst) begin for (i = 0; i <= 4; i = i + 1) p[i] <= 0; end
    else begin p[0] <= t; for (i = 1; i <= 4; i = i + 1) p[i] <= p[i-1]; end
  assign y = p[4];
endmodule
module top(input clk, input rst, input [10:0] a, input [10:0] b, input [7:0] d, output [7:0] y);
  mid m(.clk(clk), .rst(rst), .a(a), .b(b), .d(d), .y(y));
endmodule"; }
primes "&" >"$W/primes_ref.v"; primes "|" >"$W/primes_impl.v"
C primes_ref; C primes_impl
L budget primes_ref primes_impl --set formal.work_budget=1
[[ "$V" == PROVEN-bounded* ]] || { echo "$OUT"; bad "the small budget gave '$V', not a bounded proof"; }
L budget primes_ref primes_impl --set formal.work_budget=1
echo "$OUT" | grep -q "^lec\[hier\]: 'mid' PROVEN-bounded.*(cache)" || { echo "$OUT"; bad "the same small budget did not replay"; }
same_as_cold "a larger budget" budget primes_ref primes_impl
[ "$V" = REFUTED-cex ] || bad "the broken tap gave '$V' under the default budget, not REFUTED-cex"

fi

[ "$fail" -eq 0 ] && echo "PASS: warm verdicts match runs without a cache"
exit $fail
