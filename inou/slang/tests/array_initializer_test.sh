#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# The power-on contents a source gives to a WHOLE array reach the design: a
# declaration initializer (`logic [7:0] m [0:3] = '{1, 2, 3, 4}`, a packed
# `logic [3:0][7:0] s = 32'h…`, a constant table nothing writes, an output port)
# and `initial m = '{…}` or `initial for (…) m[i][j] = …`. They used to be
# dropped with `var-init-ignored` or `initial-ignored`.
#
#   1. each spelling is equivalent to the same contents written one entry at a
#      time in an `initial` block, and one wrong entry in any array is refuted
#   2. an `initial` block overrides a declaration wherever the two sit
#   3. contents that differ from an asynchronous reset are refused; equal ones,
#      and those a synchronous reset replaces as ordinary data, are kept
#   4. unknown bits of a memory stay unknown
#   5. what is not carried still warns: unknown bits of a constant table, a
#      partly written packed register, a simulation-sized array (without
#      building its contents), and entry writes to an array past the size limit
#   6. a register with an initializer and no reset is not reported to have one
#   7. a constant written to the whole of an array while running gives each entry
#      its own part, also when the range is ascending

set -u
LHD=${LHD:-lhd/lhd}
W="${TEST_TMPDIR:-$(mktemp -d)}"
mkdir -p "$W"
fail=0
say() { if [ "$1" = 0 ]; then echo "ok: $2"; else echo "FAIL: $2"; fail=1; fi; }

# design FILE HOW [ARRAY]: HOW is decl (declaration initializers), block (whole
# or looped `initial` writes) or entry (one entry at a time); ARRAY gets one wrong entry.
design() {
  python3 - "$W/$1.sv" "$2" "${3:-}" <<'PY'
import sys
path, how, wrong = sys.argv[1:]
# name: declaration, whole-array constant, entries (lvalue suffix, value), read, write
A = {
    'pm': ('logic [3:0][7:0] pm', "32'h44332211", [(f'[{i}]', 0x11 * (i + 1)) for i in range(4)], 'pm ^ {4{pm[a]}}', 'pm[a] <= d'),
    'pf': ('logic [3:0][7:0] pf', "'{8'h4a, 8'h3a, 8'h2a, 8'h1a}", [(f'[{i}]', 0x1a + 0x10 * i) for i in range(4)], 'pf', 'pf <= {pf[2:0], d}'),
    'pa': ('logic [0:3][7:0] pa', "32'h15253545", [(f'[{i}]', 0x15 + 0x10 * i) for i in range(4)], 'pa ^ pa[a]', 'pa[a] <= d'),
    'um': ('logic [7:0] um [0:3]', "'{8'h16, 8'h26, 8'h36, 8'h46}", [(f'[{i}]', 0x16 + 0x10 * i) for i in range(4)], '{um[3], um[2], um[1], um[0]} ^ um[a]', 'um[a] <= d'),
    'ud': ('logic [7:0] ud [4:1]', "'{8'h47, 8'h37, 8'h27, 8'h17}", [(f'[{i + 1}]', 0x17 + 0x10 * i) for i in range(4)], '{ud[4], ud[3], ud[2], ud[1]} ^ ud[a + 3\'d1]', "ud[a + 3'd1] <= d"),
    'u2': ('logic [7:0] u2 [0:1][0:1]', "'{'{8'h18, 8'h28}, '{8'h38, 8'h48}}", [(f'[{i // 2}][{i % 2}]', 0x18 + 0x10 * i) for i in range(4)], '{u2[1][1], u2[1][0], u2[0][1], u2[0][0]} ^ u2[a[1]][a[0]]', 'u2[a[1]][a[0]] <= d'),
    'us': ('pair us [0:3]', "'{8'h19, 8'h29, 8'h39, 8'h49}", [(f'[{i}]', 0x19 + 0x10 * i) for i in range(4)], '{us[3], us[2], us[1], us[0]} ^ us[a].lo', 'us[a] <= d'),
    'ur': ('logic [7:0] ur [0:3]', "'{0: 8'h1b, default: 8'h2b}", [('[0]', 0x1b)] + [(f'[{i}]', 0x2b) for i in range(1, 4)], '{ur[3], ur[2], ur[1], ur[0]} ^ ur[a]', None),
}
o = ['module arrays(input clk, input we, input [1:0] a, input [7:0] d, input [2:0] sel, output logic [31:0] y,',
     '  output logic [7:0] uo [0:3]' + (" = '{8'h1c, 8'h2c, 8'h3c, 8'h4c}" if how == 'decl' and wrong != 'uo' else " = '{8'h1c, 8'h2c, 8'h3c, 8'h4d}" if how == 'decl' else '') + ');',
     '  typedef struct packed {logic [4:0] hi; logic [2:0] lo;} pair;', '  integer i, j;']
read, write = [], ['uo[a] <= d']
if how != 'decl':
    o.append('  initial begin ' + ' '.join(f"uo[{i}] = 8'd{0x1c + 0x10 * i + (i == 3 and wrong == 'uo')};" for i in range(4)) + ' end')
for k, (n, (decl, whole, entries, r, w)) in enumerate(A.items()):
    # The last entry is the most significant byte of the packed value.
    entries = [(s, v + (n == wrong and e == len(entries) - 1)) for e, (s, v) in enumerate(entries)]
    init = '  initial begin ' + ' '.join(f"{n}{s} = 8'd{v};" for s, v in entries) + ' end'
    if how == 'entry' or n == wrong:
        o += [f'  {decl};', init]
    elif how == 'decl':
        o.append(f'  {decl} = {whole};')
    elif n == 'u2':
        o += [f'  {decl};', "  initial for (i = 0; i < 2; i = i + 1) for (j = 0; j < 2; j = j + 1) u2[i][j] = 8'h18 + 8'h20 * i + 8'h10 * j;"]
    else:
        o += [f'  {decl};', f'  initial {n} = {whole};']
    read.append(f"      3'd{k}: y = {r};")
    if w:
        write.append(w)
o += ['  always_comb case (sel)'] + read + ["      default: y = '0;", '    endcase', '  always @(posedge clk) if (we) begin ' + ' '.join(w + ';' for w in write) + ' end', 'endmodule']
open(path, 'w').write('\n'.join(o) + '\n')
PY
}
compile() {  # FILE: library in $W/FILE.lg, diagnostics in $W/FILE.jsonl
  rm -f "$W/$1.jsonl"
  "$LHD" compile "$W/$1.sv" --reader slang --top "${2:-arrays}" --emit-dir "lg:$W/$1.lg" --emit "verilog:$W/$1.v" \
    --emit "diagnostics:$W/$1.jsonl" --workdir "$W/$1.w" -q >"$W/$1.log" 2>&1
}
codes() { grep -o '"code":"[^"]*"' "$W/$1.jsonl" 2>/dev/null | sort -u | cut -d'"' -f4 | tr '\n' ' '; }
verdict() {  # REF IMPL
  "$LHD" --set lhd.jobs=2 lec --ref "lg:$W/$1.lg" --impl "lg:$W/$2.lg" --top arrays --set formal.effort=proof --set formal.simfail_run=false \
    --workdir "$W/lec_$2" 2>&1 | grep -oE "^lec: '[^']*' [A-Z]+-[a-z]+" | tail -1 | sed 's/.* //'
}

design entry entry
design decl decl
design block block
WRONG="pm pf pa um ud u2 us ur uo"
for n in $WRONG; do design "bad_$n" decl "$n"; done
for n in entry decl block $(printf 'bad_%s ' $WRONG); do compile "$n" & done
wait
for n in entry decl block; do
  [ -d "$W/$n.lg" ] && [ -z "$(codes $n)" ]; say $? "$n compiles without a warning ($(codes $n))"
done
for n in decl block $(printf 'bad_%s ' $WRONG); do verdict entry "$n" >"$W/$n.verdict" & done
wait
for n in decl block; do
  v=$(cat "$W/$n.verdict"); [ "$v" = PROVEN-full ]; say $? "$n is equivalent to the entry-by-entry contents ($v)"
done
for n in $WRONG; do
  v=$(cat "$W/bad_$n.verdict"); [[ "$v" == REFUTED-* ]]; say $? "one wrong entry of $n is refuted ($v)"
done

small() {  # NAME DECLARATIONS CLOCKED: one 4-entry array s
  cat >"$W/$1.sv" <<SV
module $1(input clk, input rst, input we, input [1:0] a, input [7:0] d, output [31:0] y, output [7:0] q);
  $2
  assign q = s[a];
  assign y = ${4:-s};
  $3
endmodule
SV
  compile "$1" "$1"
}
U='{s[3], s[2], s[1], s[0]}' W1='always @(posedge clk) if (we) s[a] <= d;'
AR='always @(posedge clk or posedge rst) if (rst) s <='
small order "logic [7:0] s [0:3] = '{8'h11, 8'h22, 8'h33, 8'h44}; if (1) begin : g initial s[2] = 8'h99; end" "$W1" "$U"
grep -Eq "INIT\([0-9]+'sh44992211\)" "$W/order.v"; say $? "an initial block overrides the declaration"

# A concatenation initializes each operand, a register or an array, with its
# slice; of two values the later one stays (l).
cat_design() {
  cat >"$W/$1.sv" <<SV
module arrays(input clk, input we, input [1:0] a, input [7:0] d, output [31:0] y, output [7:0] q, r);
  logic [7:0] m [0:3]; logic [3:0][7:0] s; logic [3:0] h, l;
  initial begin $2 end
  always @(posedge clk) if (we) begin m[a] <= d; s[a] <= d; {h, l} <= d; end
  assign y = {m[3], m[2], m[1], m[0]} ^ s; assign q = m[a] ^ s[a]; assign r = {h, l};
endmodule
SV
  compile "$1"
}
cat_design cat1 "{h, l, m[1], m[0]} = 24'h352211; {m[3], m[2]} = 16'h4433; {s, l} = 36'h0a0b0c0d6;"
cat_design cat2 "h = 3; l = 6; m[0] = 8'h11; m[1] = 8'h22; m[2] = 8'h33; m[3] = 8'h44; s[0] = 8'h0d; s[1] = 8'h0c; s[2] = 8'h0b; s[3] = 8'h0a;"
v=$(verdict cat2 cat1); [ -z "$(codes cat1)" ] && [[ "$v" == PROVEN-* ]]; say $? "a concatenation is equivalent to separate writes ($v $(codes cat1))"
cat_design cat3 "{h, l, m[1], m[0]} = 24'h362210; {m[3], m[2]} = 16'h4433; s = 32'h0a0b0c0d;"
v=$(verdict cat2 cat3); [[ "$v" == REFUTED-* ]]; say $? "a wrong slice is refuted ($v)"

small same "logic [3:0][7:0] s = 32'h44332211;" "$AR 32'h44332211; else if (we) s[a] <= d;"
[ "$(codes same)" = "reg-init-and-reset " ] && [ -s "$W/same.v" ]; say $? "contents equal to the asynchronous reset are kept ($(codes same))"
small clash "logic [3:0][7:0] s = 32'h44332211;" "$AR 32'h0; else if (we) s[a] <= d;"
rc=$?; [ $rc != 0 ] && [[ "$(codes clash)" == *reset-init-mismatch* ]]; say $? "other contents next to an asynchronous reset are refused"
small lanes "logic [3:0][7:0] s = 32'h11111111;" "$AR 32'h44332211; else if (we) s[a] <= d;"
rc=$?; [ $rc != 0 ] && [[ "$(codes lanes)" == *reset-init-mismatch* ]]; say $? "also when the reset loads a pattern"
small sync "logic [3:0][7:0] s = 32'h44332211;" "always @(posedge clk) if (rst) s <= 32'h0; else if (we) s[a] <= d;"
[ -z "$(codes sync)" ] && grep -q "\[3\] = 8'h44;" "$W/sync.v"; say $? "a synchronous reset keeps other power-on contents ($(codes sync))"

small unknown "logic [7:0] s [0:3] = '{8'h11, 8'hxx, 8'h33, 8'h44};" "$W1" "$U"
[ -z "$(codes unknown)" ] && grep -q "'sb0100010000110011xxxxxxxx00010001)" "$W/unknown.v"; say $? "an x entry of a memory stays unknown ($(codes unknown))"
small lut "logic [7:0] s [0:3] = '{8'h11, 8'hxx, 8'h33, 8'h44};" "" "$U"
[[ "$(codes lut)" == *var-init-ignored* ]]; say $? "the x bits of a constant table warn ($(codes lut))"
small partly "logic [3:0][7:0] s; initial begin s[0] = 8'h11; s[1] = 8'h22; end" "always @(posedge clk) if (we) s[2:1] <= {d, d};"
[ "$(codes partly)" = "initial-ignored " ]; say $? "a partly specified flat register keeps its warning ($(codes partly))"
small huge "logic [7:0] m [0:134217727] = '{default: 0}; logic [3:0][7:0] s; always_comb s = {4{m[{25'd0, a}]}};" "always @(posedge clk) if (we) m[a] <= d;"
[[ "$(codes huge)" == *var-init-ignored* ]]; say $? "a simulation-sized array keeps its warning ($(codes huge))"

small limit "logic [4095:0] m [0:1023]; logic [3:0][7:0] s; initial for (int i = 0; i < 1024; i++) m[i] = 5; always_comb s = m[{8'd0, a}][31:0];" \
      "always @(posedge clk) if (we) m[{8'd0, a}] <= {512{d}};"
[[ "$(codes limit)" == *initial-ignored* ]]; say $? "entry writes past the size limit warn ($(codes limit))"

small plain "logic [3:0][7:0] s; logic [7:0] r = 8'h35; always_comb s = {4{r}};" "always @(posedge clk) if (we) r <= d;"
[ -z "$(codes plain)" ] && grep -q "initial r = .*35" "$W/plain.v"; say $? "a register without a reset is not reported to have one ($(codes plain))"

whole() {  # NAME DECLARATION WRITE
  cat >"$W/$1.sv" <<SV
module arrays(input clk, input en, input we, input [1:0] a, input [7:0] d, output [7:0] q);
  logic $2;
  assign q = s[a];
  always @(posedge clk) if (en) $3 else if (we) s[a] <= d;
endmodule
SV
  compile "$1"
}
E1="s[0] <= 8'h11; s[1] <= 8'h22; s[2] <= 8'h33; s[3] <= 8'h44;"
P1="s <= '{8'h11, 8'h22, 8'h33, 8'h44};" P2="s <= '{8'h11, 8'h22, 8'h34, 8'h44};" P4="s <= '{8'h44, 8'h33, 8'h22, 8'h11};"
whole up_each '[7:0] s [0:3]' "begin $E1 end" & whole up_whole '[7:0] s [0:3]' "$P1" & whole up_wrong '[7:0] s [0:3]' "$P2" &
whole down_each '[7:0] s [3:0]' "begin $E1 end" & whole down_whole '[7:0] s [3:0]' "$P4" & whole down_wrong '[7:0] s [3:0]' "$P1" &
whole pk_each '[0:3][7:0] s' "begin $E1 end" & whole pk_whole '[0:3][7:0] s' "s <= 32'h11223344;" & whole pk_wrong '[0:3][7:0] s' "s <= 32'h44332211;" &
wait
# Copying a register array to a combinational one, with two dimensions.
copy() {
  cat >"$W/$1.sv" <<SV
module arrays(input clk, input we, input [1:0] a, input [7:0] d, output [7:0] q);
  logic [7:0] s [0:1][0:1] = '{'{1, 2}, '{3, 4}};
  always @(posedge clk) if (we) s[a[1]][a[0]] <= d;
  $2
endmodule
SV
  compile "$1"
}
copy direct "assign q = s[a[1]][a[0]];" & copy copied "logic [7:0] t [0:1][0:1]; assign t = s; assign q = t[a[1]][a[0]];" & wait
v=$(verdict direct copied); [[ "$v" == PROVEN-* ]]; say $? "a combinational copy of an array reads the same entries ($v)"
for n in up down pk; do
  v=$(verdict ${n}_each ${n}_whole); [[ "$v" == PROVEN-* ]]; say $? "$n: a constant written to the whole array gives every entry its part ($v)"
  v=$(verdict ${n}_each ${n}_wrong); [[ "$v" == REFUTED-* ]]; say $? "$n: a wrong part is refuted ($v)"
done
exit $fail
