#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# `initial-ignored` reports what the reader's initial-block harvest dropped,
# and only that. A block whose constant register and memory initialization was
# kept whole (direct writes, an element list, a constant-bounded for loop with
# values from its counter, a value computed in a plain variable that only the
# block uses) is silent; a block with a non-constant write, an
# x/z value, a system task, a loop that does not fold, a delay, or element
# writes no memory takes warns, naming the first such thing at its line.

set -u

LHD=${LHD:-lhd/lhd}
W="${TEST_TMPDIR:-$(mktemp -d)}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# <name> <initial-block body> [extra declarations]
fixture() {
  cat >"$W/$1.v" <<SV
module $1(input clk, input we, input [1:0] wa, ra, input [7:0] wd, d, output [7:0] rd, cnt);
  reg [7:0] m [0:3];
  reg [7:0] q;
  integer k;${3:+ $3}
  initial begin
    $2
  end
  always @(posedge clk) begin
    if (we) m[wa] <= wd;
    q <= q + 8'd1;
  end
  assign rd  = m[ra];
  assign cnt = q;
endmodule
SV
}

compile() { # <name>: compile to Verilog, diagnostics in $W/<name>.jsonl
  rm -f "$W/$1.jsonl"
  "$LHD" compile "$W/$1.v" --reader slang --top "$1" --emit verilog:"$W/$1_out.v" \
    --emit diagnostics:"$W/$1.jsonl" --workdir "$W/$1" -q >"$W/$1.log" 2>&1 \
    || { cat "$W/$1.log" >&2; fail "$1 did not compile"; }
}

# Kept whole: silent, and the contents reach the output.
fixture kept_loop "for (k = 0; k < 4; k = k + 1) m[k] = 8'h11 * (k + 1); q = 8'h3c;"
fixture kept_list "m[0] = 8'h01; m[1] = 8'h02; m[2] = 8'h03; m[3] = 8'h04;"
fixture kept_header_counter "for (int i = 0; i < 4; i++) m[i] = 8'(i + 5);"
fixture kept_branch 'if (0) $readmemh("absent.hex", m); else q = 60;'
fixture kept_body_counter "for (k = 0; k < 4; k = k + 1) begin m[k] = k; k = k + 1; m[k] = k + 16; end"
for t in kept_loop kept_list kept_header_counter kept_branch kept_body_counter; do
  compile "$t"
  if grep -q '"initial-ignored"' "$W/$t.jsonl" 2>/dev/null; then
    cat "$W/$t.jsonl" >&2
    fail "$t: a fully harvested initial block was reported as ignored"
  fi
done
grep -Eq "initial q = .*3c" "$W/kept_branch_out.v" || fail "kept_branch lost its live initializer"
grep -Eq "INIT\([0-9]+'sh44332211\)" "$W/kept_loop_out.v" || fail "kept_loop lost its memory contents"
grep -Eq "initial q = .*3c" "$W/kept_loop_out.v" || fail "kept_loop lost its register power-on value"
grep -Eq "INIT\([0-9]+'sh4030201\)" "$W/kept_list_out.v" || fail "kept_list lost its memory contents"
grep -Eq "INIT\([0-9]+'sh8070605\)" "$W/kept_header_counter_out.v" || fail "kept_header_counter lost its memory contents"
grep -Eq "INIT\([0-9]+'sh13021100\)" "$W/kept_body_counter_out.v" || fail "kept_body_counter does not step the counter that its body writes"

# A plain variable of the block carries a value from one statement to the next.
# <name> <declarations> <initial-block body> <INIT, as m[3]m[2]m[1]m[0]>
kept_scratch() {
  fixture "$1" "$3" "$2"
  compile "$1"
  if grep -q '"initial-ignored"' "$W/$1.jsonl" 2>/dev/null; then
    cat "$W/$1.jsonl" >&2
    fail "$1: a block whose variable has a constant value was reported as ignored"
  fi
  grep -Eq "INIT\([0-9]+'sh$4\)" "$W/$1_out.v" || { grep INIT "$W/$1_out.v" >&2; fail "$1: wrong memory contents"; }
}
kept_scratch scratch_index "integer p;" "for (k = 0; k < 4; k = k + 1) begin p = 3 * k + 1; m[k] = p[7:0]; end" "a070401"
kept_scratch scratch_running "integer p;" "p = 5; for (k = 0; k < 4; k = k + 1) begin m[k] = p; p = p + 2; end" "b090705"
kept_scratch scratch_update "integer p; reg [7:0] s;" "p = 1; p += 2; s = 8'h10; s[3:0] = p; s = s + 1; {p, s} = {24'd0, s, s}; for (k = 0; k < 4; k = k + 1) m[k] = s + p;" "28282828"
kept_scratch scratch_automatic "" "for (k = 0; k < 4; k = k + 1) begin automatic int x = k * 2; x++; m[k] = x; end" "7050301"
kept_scratch scratch_counter "integer p;" "for (p = 0; p < 4; p = p + 1) m[p] = 8'h77; p = 0; for (; p < 4; p = p + 1) m[p] = p + 1;" "4030201"
kept_scratch scratch_branch "integer p;" "p = 2; if (p == 2) p = 6; else p = d; for (k = 0; k < 4; k = k + 1) m[k] = p;" "6060606"

# More entries than unroll_limit: walked, since an initial loop builds no logic.
cat >"$W/deep.v" <<'SV'
module deep(input clk, we, input [12:0] wa, ra, input wd, output rd);
  reg m [0:8191];
  integer k;
  initial for (k = 0; k < 8192; k = k + 1) m[k] = k[0];
  always @(posedge clk) if (we) m[wa] <= wd;
  assign rd = m[ra];
endmodule
SV
compile deep
if grep -q '"initial-ignored"' "$W/deep.jsonl" 2>/dev/null; then
  cat "$W/deep.jsonl" >&2
  fail "deep: the contents of an 8192-entry memory were ignored"
fi
# The alternating bits fill 2048 hex digits, beyond some grep repetition limits.
python3 - "$W/deep_out.v" <<'CHECK' || fail "deep: wrong memory contents"
import re, sys
with open(sys.argv[1]) as src:
    sys.exit(not re.search(r"INIT\([0-9]+'sh0?a{2048}\)", src.read()))
CHECK

# Verilog functions default to static lifetime. This table uses only scratch
# locals assigned on every path. A read of retained state must still warn.
for mode in stateless stateful; do
  if [[ $mode == stateless ]]; then
    other="scratch = 8'hb2;"
  else
    other="scratch = scratch + 1;"
  fi
  cat >"$W/$mode.v" <<SV
module $mode(input [1:0] addr, output [7:0] data);
  function [7:0] lookup(input idx);
    reg [7:0] scratch;
    begin
      if (idx) scratch = 8'ha1; else $other
      lookup = scratch;
    end
  endfunction
  function [7:0] entry(input [1:0] idx);
    reg [7:0] value;
    begin value = lookup(idx[0]); entry = value + idx[1]; end
  endfunction
  reg [7:0] rom [0:3];
  integer i;
  initial for (i = 0; i < 4; i = i + 1) rom[i] = entry(i);
  assign data = rom[addr];
endmodule
SV
  compile "$mode"
done
for item in '0 b2' '1 a1' '2 b3' '3 a2'; do
  read -r addr value <<<"$item"
  grep -Eq "rom_data\[$addr\] = [0-9]+'sh$value;" "$W/stateless_out.v" || fail "static function ROM lost entry $addr"
done
grep -q '"initial-ignored"' "$W/stateful.jsonl" || fail "folded a function that reads retained state"

# Dropped: warns, names it, and points at its line (line 6 is the block body).
check_dropped() { # <name> <initial-block body> <expected ERE in the message> [line]
  fixture "$1" "$2"
  compile "$1"
  python3 - "$W/$1.jsonl" "$3" "${4:-6}" "$1" <<'CHECK' || exit 1
import json, re, sys
path, pattern, line, name = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]
try:
  with open(path) as stream:
    found = [d for d in map(json.loads, filter(str.strip, stream)) if d.get('code') == 'initial-ignored']
except FileNotFoundError:
  found = []
if len(found) != 1:
  raise SystemExit(f'FAIL: {name}: expected one initial-ignored warning, got {found}')
d = found[0]
if not re.search(pattern, d['message']):
  raise SystemExit(f'FAIL: {name}: the warning does not name what was ignored: {d["message"]}')
if (d.get('span') or {}).get('start_line') != line:
  raise SystemExit(f'FAIL: {name}: the warning points at {d.get("span")}, not line {line}')
CHECK
}
check_dropped nonconst_write "m[0] = d;" "element write to 'm' whose index or value is not a known constant"
check_dropped unknown_value "q = 8'hxx;" "value for 'q' that is not a known constant"
check_dropped system_task "q = 8'h01; \$display(\"q\");" "call to \\\$display"
check_dropped loop_not_folding "for (k = 0; k < d; k = k + 1) m[k] = 8'h00;" "for loop whose bounds or steps do not fold"
check_dropped delayed "#5 q = 8'h01;" "Timed statement"
# A value that is not known, or that the hardware shows, does not count as one.
check_dropped scratch_nonconst "k = d; m[0] = k;" "a value for 'k' that is not a known constant"
check_dropped scratch_maybe "k = 1; if (we) k = 2; m[k] = 8'h01;" "conditional initializer with a nonconstant guard"
check_dropped scratch_nonblocking "k = 1; k <= 2; m[k] = 8'h01;" "nonblocking write"
check_dropped scratch_operand "k = 1; m[k++] = 8'h01;" "operands write a variable"
check_dropped scratch_unset "m[k] = 8'h01;" "element write to 'm' whose index or value is not a known constant"
check_dropped loop_too_long "for (k = 0; k >= 0; k = k + 1) m[k[1:0]] = 8'h00;" "for loop past the 1048576 iterations"
# A bit of a plain vector is not a memory element: no memory keeps it.
check_dropped vector_bit "q[3] = 1'b1;" "a write to part of 'q'"

echo "PASS: initial_ignored"
