#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# A packed 2-D register array that is written as a whole (`s <= d`) is a Memory without write ports. Its contents before the
# first write are as unknown as a plain register's, so a correct flat copy must be proven and a wrong one refuted, with and
# without the reset steps in the checked window (formal.phase=full).

set -u

LHD=./bazel-bin/lhd/lhd
if [ ! -x "$LHD" ]; then
  if [ -x ./lhd/lhd ]; then LHD=./lhd/lhd; else
    echo "FAIL: could not find the lhd binary in $(pwd)"; exit 1; fi
fi

WORK="${TEST_TMPDIR:-/tmp/lecpacked}"
mkdir -p "$WORK"
fail=0
cases=()

ports='input clk, input rst, input en, input ld, input a, input [7:0] d, output [7:0] v, output [3:0] q'
# check <case> <wanted verdict> <implementation file> [lhd args]: <case>_ref.v against it in both phases, in the background. A
# second verdict after a comma is the one wanted with formal.phase=full.
check() {
  local tag=$1 want=$2 impl=$3 ph
  shift 3
  for ph in after_reset full; do
    [ $ph = full ] && want=${want#*,}
    cases+=("${tag}_$ph|${want%,*}")
    $LHD lec --set formal.simfail_run=false --set lhd.jobs=2 --set formal.effort=proof --set formal.phase=$ph --ref "$WORK/${tag%%-*}_ref.v" \
         --impl "$impl" "$@" --workdir "$WORK/w_${tag}_$ph" > "$WORK/${tag}_$ph.log" 2>&1 &
  done
}
# array <name> <reference statements> <correct flat statements> <wrong flat statements>
array() {
  local kind
  printf 'module d(%s);\n  logic [1:0][3:0] s; assign v = s; assign q = s[1];\n%s\nendmodule\n' "$ports" "$2" > "$WORK/$1_ref.v"
  printf 'module d(%s);\n  reg [3:0] x, y; assign v = {x, y}; assign q = x;\n%s\nendmodule\n' "$ports" "$3" > "$WORK/$1-good.v"
  printf 'module d(%s);\n  reg [3:0] x, y; assign v = {x, y}; assign q = x;\n%s\nendmodule\n' "$ports" "$4" > "$WORK/$1-bad.v"
  check "$1-good" "PROVEN-*" "$WORK/$1-good.v" --top d
  check "$1-bad" "REFUTED-cex" "$WORK/$1-bad.v" --top d
}
finish() {
  wait
  local c tag want got
  for c in "${cases[@]}"; do
    IFS='|' read -r tag want <<<"$c"
    got=$(grep -aoE "^lec: '[a-z.]+' (PROVEN|REFUTED|UNKNOWN)[A-Za-z-]*" "$WORK/$tag.log" | tail -1 | sed "s/.* //")
    case "$got" in
      $want) echo "ok: $tag -> $got" ;;
      *) echo "FAIL: $tag -> got '$got', want '$want'"; tail -3 "$WORK/$tag.log" | cut -c1-600; fail=1 ;;
    esac
  done
  cases=()
}

clocked='always @(posedge clk)'
array whole "$clocked if (en) s <= d;" "$clocked if (en) {x, y} <= d;" "$clocked if (en) {y, x} <= d;"
array rotate "$clocked if (en) s <= d; else s <= {s[0], s[1]};" "$clocked if (en) {x, y} <= d; else {x, y} <= {y, x};" \
      "$clocked if (en) {x, y} <= d; else {x, y} <= {y, y};"
array entry "$clocked begin if (en) s <= d; if (ld) s[a] <= d[7:4]; end" \
      "$clocked begin if (en) {x, y} <= d; if (ld & a) x <= d[7:4]; if (ld & !a) y <= d[7:4]; end" \
      "$clocked begin if (en) {x, y} <= d; if (ld & a & en) x <= d[7:4]; if (ld & !a) y <= d[7:4]; end"
finish
# An unknown value is written, and the enable is itself unknown until it is loaded.
array xdata "$clocked if (en) s <= ld ? d : 8'bx;" "$clocked if (en) {x, y} <= d;" "$clocked if (en) {x, y} <= d ^ {7'd0, ld};"
array xenable "reg e; $clocked begin if (ld) e <= en; if (e) s <= d; end" "reg f; $clocked begin if (ld) f <= ~en; if (!f) {x, y} <= d; end" \
      "reg f; $clocked begin if (ld) f <= ~en; if (f) {x, y} <= d; end"
# The reset value is written as a whole too: a constant, and data.
array reset "$clocked if (rst) s <= 8'h5a; else if (en) s <= d;" "$clocked if (rst) {x, y} <= 8'h5a; else if (en) {x, y} <= d;" \
      "$clocked if (rst) {x, y} <= 8'h5b; else if (en) {x, y} <= d;"
array resetdata "$clocked if (rst) s <= ~d; else if (en) s <= d;" "$clocked if (rst) {x, y} <= ~d; else if (en) {x, y} <= d;" \
      "$clocked if (rst) {x, y} <= d; else if (en) {x, y} <= d;"
finish
# The blocking temporary is a register as wide as the array, but it is not where the array is stored.
array temporary "$clocked begin if (en) s <= d; if (ld) s[1] <= 0; end" \
      "reg [7:0] n; $clocked begin n = {x, y}; if (en) n = d; if (ld) n[7:4] = 0; {x, y} <= n; end" \
      "reg [7:0] n; $clocked begin n = {x, y}; if (en) n = d; if (ld) n[7:4] = 1; {x, y} <= n; end"

# The implementation resets an array of the same name to 0. A reference without a reset accepts that after the reset, but
# formal.phase=full also compares the reset steps, where the reference stores what is written. A reference with another reset
# value never accepts it.
cat > "$WORK/zero.prp" <<'P'
pub mod d(clk:Clock, rst:Reset, en:Bool, ld:Bool, a:U1, d:U8) -> (v:U8@[], q:U4@[]) {
  reg s:[2]U4:[clock_pin=clk, reset_pin=rst] = 0
  v = s[0] | (s[1] << 4)
  q = s[1]
  if en { s[0] = d#[0..=3]
          s[1] = d#[4..=7] }
}
P
sed -e '/s\[0\] = /,$d' "$WORK/zero.prp" > "$WORK/entry.prp"
printf '  if en { s[a] = d#[0..=3] }\n}\n' >> "$WORK/entry.prp"
# adopt <name> <wanted> <reference statements> [implementation]
adopt() {
  printf 'module d(%s);\n  logic [1:0][3:0] s; assign v = s; assign q = s[1];\n%s\nendmodule\n' "$ports" "$3" > "$WORK/$1_ref.v"
  check "$1-zero" "$2" "$WORK/${4:-zero}.prp" --ref-top d --impl-top d
}
adopt none "PROVEN-*,REFUTED-cex" "$clocked if (en) s <= d;"
adopt same "PROVEN-*" "$clocked if (rst) s <= 0; else if (en) s <= d;"
adopt other "REFUTED-cex" "$clocked if (rst) s <= 8'h11; else if (en) s <= d;"
adopt data "REFUTED-cex" "$clocked if (rst) s <= ~d; else if (en) s <= d;"
# ...also when entries are written one by one, so that the array has a write port beside its reset.
adopt samentry "PROVEN-*" "$clocked if (rst) s <= 0; else if (en) s[a] <= d[3:0];" entry
adopt otherentry "REFUTED-cex" "$clocked if (rst) s <= 8'h11; else if (en) s[a] <= d[3:0];" entry
adopt dataentry "REFUTED-cex" "$clocked if (rst) s <= ~d; else if (en) s[a] <= d[3:0];" entry
finish
# The same with the reset of the implementation written as a whole.
same_name() {
  printf 'module d(%s);\n  logic [1:0][3:0] s; assign v = s; assign q = s[1];\n%s\nendmodule\n' "$ports" "$3" > "$WORK/$1_ref.v"
  printf 'module d(%s);\n  logic [1:0][3:0] s; assign v = s; assign q = s[1];\n%s\nendmodule\n' "$ports" "$4" > "$WORK/$1-verilog.v"
  check "$1-verilog" "$2" "$WORK/$1-verilog.v" --top d
}
noreset="$clocked if (en) s <= d;"
same_name added "PROVEN-*,REFUTED-cex" "$noreset" "$clocked if (rst) s <= 0; else if (en) s <= d;"
same_name wrongdata "REFUTED-cex" "$noreset" "$clocked if (rst) s <= 0; else if (en) s <= ~d;"
same_name wrongvalue "REFUTED-cex" "$clocked if (rst) s <= 1; else if (en) s <= d;" "$clocked if (rst) s <= 0; else if (en) s <= d;"
same_name lostreset "REFUTED-cex" "$clocked if (rst) s <= 0; else if (en) s <= d;" "$noreset"
finish

# pair <name> <wanted> <reference statements> <implementation statements>: both sides free. State is what the statements declare.
iface='input clk, input rst, input we, input [1:0] a, input [1:0] ra, input [3:0] d, input [15:0] db, output [3:0] q, y, output [15:0] p, output co'
pair() {
  local side stmts
  for side in ref impl; do
    stmts=$3
    [ $side = impl ] && stmts=$4
    printf 'module d(%s);\n  reg c; always @(posedge clk) if (rst) c <= 0; else c <= we; assign co = c;\n%s\nendmodule\n' "$iface" "$stmts" > "$WORK/$1_$side.v"
  done
  check "$1" "$2" "$WORK/$1_impl.v" --top d
}
rest='assign y = 0; assign p = 0;'
port='if (we) m[a] <= d;'
# The reset writes the whole of an array that also has power-on contents. The contents before the reset are not compared after it.
over() { echo "reg [3:0][3:0] m; initial m = $1; $clocked if (rst) m <= $2; else $port assign q = m[ra]; $rest"; }
pair over_reset "REFUTED-cex" "$(over "16'h1234" "16'h5678")" "$(over "16'h1234" "16'h5679")"
pair over_start "PROVEN-*" "$(over "16'h1234" "16'h5678")" "$(over "16'h1235" "16'h5678")"
# Unknown bits of a reset value are unknown in the reference; an array that takes a constant on every clock is not reset by it.
pair over_unknown "PROVEN-*" "$(over "16'h1234" "16'b0101x11001x11x00")" "$(over "16'h1234" "16'b0101011001011100")"
pair every_clock "PROVEN-*" "reg [3:0][3:0] m; $clocked m <= 16'h022e; assign q = m[ra]; assign p = m; assign y = 0;" \
     "reg [6:0] l; reg [8:0] h; wire [15:0] m = {h, l}; $clocked {h, l} <= 16'h022e; assign q = m[ra*4 +: 4]; assign p = m; assign y = 0;"
finish
# The reference clears the array itself, with a start-up counter or with a constant. A reset of the implementation to
# something else is a difference: that state is not unknown in the reference.
count="reg [2:0] n = 0; $clocked if (!n[2]) n <= n + 1;"
pair selfclear "REFUTED-cex" "reg [3:0][3:0] m; $count $clocked if (!n[2]) m[n[1:0]] <= 0; else $port assign q = m[ra]; $rest" \
     "reg [3:0][3:0] m; $count $clocked if (rst) m <= 16'h5555; else if (n[2] && we) m[a] <= d; else if (!n[2]) m[n[1:0]] <= 0; assign q = m[ra]; $rest"
pair selfconst "REFUTED-cex" "reg [3:0][3:0] m; $clocked m <= 16'h1111; assign q = m[ra]; $rest" \
     "reg [3:0][3:0] m; $clocked if (rst) m <= 16'h5555; else m <= 16'h1111; assign q = m[ra]; $rest"
# A register as wide as the array is not its storage.
split='reg [3:0] z0, z1, z2, z3; always @(posedge clk) if (we) case (a) 0: z0 <= d; 1: z1 <= d; 2: z2 <= d; 3: z3 <= d; endcase assign q = ra == 0 ? z0 : ra == 1 ? z1 : ra == 2 ? z2 : z3; assign y = 0;'
pair width "PROVEN-*" "reg [3:0][3:0] m; $clocked $port assign q = m[ra]; assign y = 0; reg [7:0] h, l; $clocked if (rst) {h, l} <= 0; else {h, l} <= db; assign p = {h, l};" \
     "$split reg [15:0] r; $clocked if (rst) r <= 0; else r <= db; assign p = r;"
finish
# Power-on contents: an array against a flat register, in both directions, and arrays with other names in another order.
array_of() { echo "reg [3:0][3:0] m; initial m = $1; $clocked $port assign q = m[ra]; $rest"; }
flat_of() { echo "reg [15:0] m; initial m = $1; $clocked if (we) m[a*4 +: 4] <= d; assign q = m[ra*4 +: 4]; $rest"; }
pair start_flat "PROVEN-*" "$(array_of "16'h1234")" "$(flat_of "16'h1234")"
pair start_flatbad "REFUTED-cex" "$(array_of "16'h1234")" "$(flat_of "16'h1235")"
pair start_array "PROVEN-*" "$(flat_of "16'h1234")" "$(array_of "16'h1234")"
pair start_arraybad "REFUTED-cex" "$(flat_of "16'h1235")" "$(array_of "16'h1234")"
pair start_unknown "PROVEN-*" "$(array_of "16'b0001xx1000110100")" "$(array_of "16'b0001101000110100")"
pair start_known "REFUTED-cex" "$(array_of "16'b0001101000110100")" "$(array_of "16'b0001xx1000110100")"
# Registers without power-on contents match an array that has them once the reset loads every entry, not just one.
cleared() { echo "reg [3:0][3:0] m; initial m = 0; $clocked if (rst) begin $1 end else $port assign q = m[ra]; $rest"; }
regs() { echo "reg [3:0] m_0, m_1, m_2, m_3; $clocked if (rst) begin $1 end else if (we) case (a) 0: m_0 <= d; 1: m_1 <= d; 2: m_2 <= d; 3: m_3 <= d; endcase assign q = ra == 0 ? m_0 : ra == 1 ? m_1 : ra == 2 ? m_2 : m_3; $rest"; }
pair loads_all "PROVEN-full,PROVEN-*" "$(cleared 'm[0] <= 0; m[1] <= 0; m[2] <= 0; m[3] <= 0;')" "$(regs 'm_0 <= 0; m_1 <= 0; m_2 <= 0; m_3 <= 0;')"
pair loads_one "REFUTED-cex" "$(cleared 'm[0] <= 0;')" "$(regs 'm_0 <= 0;')"
kept() { echo "reg [3:0][3:0] $1; initial $1 = 16'h1234; $clocked if (we) $1[a] <= d; assign q = $1[ra];"; }
loaded() { echo "reg [3:0][3:0] $1; $clocked if (rst) $1 <= $2; else if (we) $1[a] <= ~d; assign y = $1[ra];"; }
pair renamed "PROVEN-*" "$(kept m) $(loaded k "16'h5678") assign p = 0;" "$(loaded t "16'h5678") $(kept s) assign p = 0;"
pair renamedbad "REFUTED-cex" "$(kept m) $(loaded k "16'h5678") assign p = 0;" "$(loaded t "16'h5679") $(kept s) assign p = 0;"
finish

if [ $fail -ne 0 ]; then echo "lec_packed_array_test: FAILED"; exit 1; fi
echo "lec_packed_array_test: PASSED"
exit 0
