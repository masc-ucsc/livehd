#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# What a loop leaves behind: its counter, the locals of its iterations, a write
# after a `break`, the registers and latches it stores, the loops of a reset arm.
# Each design was built wrong without a warning, and both sides of `lhd lec` go
# through the same loop lowering, so the reference has no loop at all.
#
#   1. each design, with its loops unrolled and with them rolled, is equivalent
#      to the reference
#   2. what the lowering cannot follow is refused: a counter written under a
#      runtime condition, a bound that the body changes, a whole latch written
#      after a runtime `break` of a rolled loop

set -u
LHD=${LHD:-lhd/lhd}
W="${TEST_TMPDIR:-$(mktemp -d)}"
mkdir -p "$W"
fail=0
say() { if [ "$1" = 0 ]; then echo "ok: $2"; else echo "FAIL: $2"; fail=1; fi; }

IO='input clk, input rst, input en, input c, input [7:0] x, input [3:0] y, output logic [7:0] o'
CK='always_ff @(posedge clk)'
AR='always_ff @(posedge clk or posedge rst) if (rst)'
NAMES=()
pair() {  # NAME BODY REFERENCE_BODY
  NAMES+=("$1")
  printf 'module %s(%s);\n%s\nendmodule\n' "$1" "$IO" "$2" >"$W/$1.sv"
  printf 'module %s(%s);\n%s\nendmodule\n' "$1" "$IO" "$3" >"$W/${1}_ref.sv"
}

# The counter: written by the body, read after the loop, and a register of the process.
pair counter_step 'integer i; assign o[7:4] = i[3:0];
   always_comb begin o[3:0] = 0; for (i = 0; i < 4; i = i + 1) begin o[3:0] = o[3:0] + x[i]; i = i + 1; o[3:0] = o[3:0] ^ {x[i], 3'"'d0}; end end" \
  'wire [3:0] n = {x[1], 2'"'b0, x[0]} + x[2]; assign o = {4'd4, n ^ {x[3], 3'd0}};"
pair counter_register "logic [2:0] i; assign o = i; $CK if (en) for (i = 0; i < 4; i++) if (x[i]) break;" \
  "logic [2:0] i; assign o = i; $CK if (en) i <= x[0] ? 0 : x[1] ? 1 : x[2] ? 2 : x[3] ? 3 : 4;"
pair counter_before "integer i; logic [7:0] q; assign o = q; $CK begin q <= i[7:0]; for (i = 0; i < 2; i = i + 1) if (x[i]) break; end" \
  "logic [1:0] i; logic [7:0] q; assign o = q; $CK begin q <= i; i <= x[0] ? 0 : x[1] ? 1 : 2; end"

# The locals of an iteration start again in the next one, also after a guard that turns out to be constant.
pair local_and_break 'function automatic logic f(input logic [1:0] v, input logic [1:0] w, input int m);
     for (int j = 0; j < 2; j++) for (int k = 0; k < m; k++) begin logic t = w[k]; if (v[k]) break; if (t) return 1; end return 0; endfunction
   assign o = f(x[1:0], y[1:0], 2);' 'assign o = !x[0] & (y[0] | (!x[1] & y[1]));'
pair local_after_guard "always_comb begin o = 0; for (int j = 0; j < 3; j++) begin
     automatic logic [3:0] t = 3; o = t; if (x[j]) ; else if (4'd1 > o) break; else t -= 1; if (t[0]) o = 1; end end" "assign o = x[2] ? 1 : 3;"
pair part_after_break "always_comb begin automatic int n = 2; o = 0; for (int j = 0; j < n; j++) begin if (x[j]) break; o[0] = y[0]; end end" "assign o = !x[0] & y[0];"
pair constant_in_arm "logic n, g; always_comb begin automatic int m = 2; n = y[0]; g = 0; if (x[0]) for (int j = 0; j < m; j++) n = 1; for (int k = 0; k < m; k++) g = n; o = g; end" \
  "assign o = x[0] | y[0];"

# State that a loop stores: every register of the other arm holds, and so does a latch.
pair register_bits "logic [1:0] q; assign o = q; $CK begin automatic int n = 2; if (rst) q <= 0; else for (int j = 0; j < n; j++) q[j] <= y[j]; end" \
  "logic [1:0] q; assign o = q; $CK q <= rst ? 0 : y[1:0];"
pair register_hold "logic [1:0] q; assign o = q; $CK begin automatic int n = 2; if (rst) q <= 0; else for (int j = 0; j < n; j++) if (x[j]) q <= y[1:0]; else q <= q; end" \
  "logic [1:0] q; assign o = q; $CK if (rst) q <= 0; else if (x[1]) q <= y[1:0];"
# The hold comes first in the body: it takes back what an earlier iteration wrote.
pair hold_first "logic [1:0] q; assign o = q; $CK begin automatic int n = 2; if (rst) q <= 0; else for (int j = 0; j < n; j++) if (x[j]) q <= q; else q <= y[1:0] + 2'(j); end" \
  "logic [1:0] q; assign o = q; $CK if (rst) q <= 0; else if (!x[1]) q <= y[1:0] + 1;"
pair hold_then_bit "logic [1:0] q; assign o = q; $CK begin automatic int n = 2; for (int j = 0; j < n; j++) begin q <= q; q[j] <= y[j]; end end" \
  "logic [1:0] q; assign o = q; $CK q[1] <= y[1];"
pair hold_memory "logic [1:0] m [2] = '{0, 0}; assign o = {m[1], m[0]}; $CK begin automatic int n = 2; for (int j = 0; j < n; j++) begin m <= m; if (x[j]) m[j] <= y[1:0]; end end" \
  "logic [1:0] p = 0, q = 0; assign o = {q, p}; $CK if (x[1]) q <= y[1:0]; $CK p <= p;"
pair hold_record "typedef struct {logic [1:0] a; logic b;} rec; rec s; assign o = {s.a, s.b}; $CK begin automatic int n = 2; for (int j = 0; j < n; j++) if (x[j]) s <= s; else begin s.a <= y[1:0] + 2'(j); s.b <= c; end end" \
  "logic [2:0] s; assign o = s; $CK if (!x[1]) s <= {2'(y[1:0] + 1), c};"
# A register that the loop only reads has its old value there, and a local that is copied to a register keeps its own bits.
pair register_before "logic [2:0] q, p; assign o = p; $CK begin automatic int n = 2; if (rst) q <= 2; else begin q <= 5; for (int j = 0; j < n; j++) p <= q ^ x[2:0]; end end" \
  "logic [2:0] q, p; assign o = p; $CK if (rst) q <= 2; else begin p <= q ^ x[2:0]; q <= 5; end"
pair local_bits "logic [3:0] r; assign o = r; $CK begin automatic int n = 2; automatic logic [3:0] t = 0; if (rst) r <= 9; else for (int j = 0; j < n; j++) begin t[j] = y[j]; r <= t; end end" \
  "logic [3:0] r; assign o = r; $CK r <= rst ? 9 : {2'd0, y[1:0]};"
pair latch_arm "logic [1:0] q; assign o = q; always_latch if (x[1]) q = x[1:0]; else if (en) begin automatic logic a = 0; for (int k = 0; k < 2; k++) begin a = ~a; q = y[1:0]; end end" \
  "logic [1:0] q; assign o = q; always_latch if (x[1] | en) q = x[1] ? x[1:0] : y[1:0];"
# Only some paths of the process write only some bits of the latch: those after the break.
pair latch_after_break "logic [3:0] q; assign o = q; always_latch if (en) for (int i = 0; i <= 1; i++) begin
     if (x[i]) begin if (x[4]) break; q = 4; end if (y[3]) q[2:1] = x[6:5]; end" \
  "logic [1:0] m; logic l; assign o = {4'd0, l, m, l}; wire go = !(x[0] & x[4]); wire w = !x[4] & (x[0] | x[1]);
   always_latch if (en & w) l = 0; always_latch if (en & (w | (go & y[3]))) m = y[3] ? x[6:5] : 2;"

# A loop in an asynchronous reset arm.
pair reset_entries "logic [3:0][1:0] m; assign o = m; $AR for (int i = 0; i < 4; i++) m[i] <= 2'(i + 1); else if (en) m[y[1:0]] <= x[1:0];" \
  "logic [1:0] p, q, r, s; assign o = {s, r, q, p}; $AR p <= 1; else if (en && y[1:0] == 0) p <= x[1:0]; $AR q <= 2; else if (en && y[1:0] == 1) q <= x[1:0];
   $AR r <= 3; else if (en && y[1:0] == 2) r <= x[1:0]; $AR s <= 0; else if (en && y[1:0] == 3) s <= x[1:0];"
pair reset_fields "typedef struct packed {logic v; logic [2:0] n;} rec; rec [1:0] m; integer i; assign o = m;
   $AR for (i = 0; i < 2; i = i + 1) begin m[i].v <= 1; m[i].n <= 3'(i); end else if (en) m[c].n <= x[2:0];" \
  "logic [2:0] p, q; assign o = {1'b1, q, 1'b1, p}; $AR p <= 0; else if (en & !c) p <= x[2:0]; $AR q <= 1; else if (en & c) q <= x[2:0];"

check() {  # NAME MODE [OPTION...]
  local n=$1 mode=$2 side
  local out="$W/$n.$mode"
  shift 2
  if ! "$LHD" "$@" compile "$W/$n.sv" --reader slang --top "$n" --emit-dir "lg:$out.lg" --emit "diagnostics:$out.jsonl" --workdir "$out.w" -q >"$out.log" 2>&1; then
    echo "does not compile" >"$out.verdict"
    return
  fi
  "$LHD" compile "$W/${n}_ref.sv" --reader slang --top "$n" --emit-dir "lg:$out.ref.lg" --workdir "$out.ref.w" -q >"$out.ref.log" 2>&1
  "$LHD" --set lhd.jobs=1 lec --ref "lg:$out.ref.lg" --impl "lg:$out.lg" --top "$n" --set formal.effort=proof --set formal.simfail_run=false \
    --workdir "$out.lec" >"$out.lec.log" 2>&1
  { grep -oE "^lec: '[^']*' [A-Z]+(-[a-z]+)?" "$out.lec.log" | tail -1 | sed 's/.* //'; grep -o '"code":"async-reset-as-sync"' "$out.jsonl"; } >"$out.verdict"
}
refused() {  # NAME MODE CODE BODY
  printf 'module %s(%s);\n%s\nendmodule\n' "$1" "$IO" "$4" >"$W/$1.sv"
  local roll=false
  [ "$2" = roll ] && roll=true
  "$LHD" --set compile.slang.roll_loops=$roll compile "$W/$1.sv" --reader slang --top "$1" --emit "verilog:$W/$1.v" --emit "diagnostics:$W/$1.jsonl" \
    --workdir "$W/$1.w" -q >"$W/$1.log" 2>&1
  local rc=$?
  [ $rc != 0 ] && grep -q "$3" "$W/$1.jsonl"
  echo $? >"$W/$1.verdict"
}
export -f check
export LHD W
for n in "${NAMES[@]}"; do
  echo "$n unroll"
  echo "$n roll --set compile.slang.roll_loops=true"
done | xargs -P 8 -L 1 bash -c 'check "$@"' _
refused counter_at_run_time unroll loop-counter-write "always_comb begin o = 0; for (int i = 0; i < 4; i++) begin if (x[i]) i = i + 1; o = o + 1; end end" &
refused moving_bound unroll non-const-loop-bound "always_comb begin automatic int n = 4; o = 0; for (int i = 0; i < n; i++) begin if (x[i]) n = i; o = o + 1; end end" &
refused rolled_latch_break roll 'may not write latch' "logic [3:0] q; assign o = q; always_latch if (en) for (int i = 0; i < 3; i++) begin if (x[i]) break; q = y + 4'(i); end" &
wait
for n in "${NAMES[@]}"; do
  for mode in unroll roll; do
    v=$(tr '\n' ' ' <"$W/$n.$mode.verdict")
    [[ "$v" == PROVEN* && "$v" != *code* ]]; say $? "$n ($mode) is equivalent to the design without the loop ($v)"
  done
done
for n in counter_at_run_time moving_bound rolled_latch_break; do
  [ "$(cat "$W/$n.verdict")" = 0 ]; say $? "$n is refused"
done
exit $fail
