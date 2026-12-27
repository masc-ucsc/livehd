#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Unknown (`?`) bits in LEC, one rule per side:
#   * a reference `?` accepts any implementation value, bit by bit, wherever it
#     sits (a reset value used to count as fully known);
#   * an implementation `?` reads 0 by default. With formal.lec.impl_x=free each
#     use is any value, so a reference that defines the bit refutes whichever
#     value it defines, while a `?` reference still proves.
# Every row runs the proof and the sampled check. `free` also has to agree with
# synthesis: a source proven against a reference is proven after mapping too.
set -euo pipefail
LHD="${LHD:-./bazel-bin/lhd/lhd}"
if [ ! -x "$LHD" ]; then LHD=./lhd/lhd; fi
LHD="$(cd "$(dirname "$LHD")" && pwd)/$(basename "$LHD")"
TECH="${LHDFAKE2N:-tech/lhdfake2n/base}"
WORK="${TEST_TMPDIR:-$(mktemp -d)}"
mkdir -p "$WORK/out"

# gen NAME BODY: one design per value of % (the unknown bit): 0, 1 and x, or ? in Pyrope.
gen() {
  local name=$1 body=$2 v unknown=x ext=v head tail=endmodule
  head='module top(input clk, input rst, input e, input [3:0] d, input [3:0] a, output [3:0] z);'
  if [[ $name == *_prp ]]; then
    unknown='?' ext=prp tail='}' head='pub mod top(e:Bool, d:U4, a:U4) -> (z:U4@[0]) {'
  fi
  for v in 0 1 x; do
    mkdir -p "$WORK/$name/$v"
    printf '%s\n%s\n%s\n' "$head" "${body//%/${v/x/$unknown}}" "$tail" > "$WORK/$name/$v/top.$ext"
  done
}

# lec TAG REF IMPL WANT [--set ...]: WANT is a verdict, or `pass`/`fail` for both efforts.
running=0
lec() {
  local tag=$1 ref=$2 impl=$3 want=$4 effort
  shift 4
  for effort in proof test; do
    (
      code=0
      "$LHD" lec --ref "$ref" --impl "$impl" --top top --set formal.effort=$effort --set formal.simfail=false \
        --set formal.work_budget=20 "$@" --workdir "$WORK/out/$tag.$effort" --result-json "$WORK/out/$tag.$effort.json" \
        > "$WORK/out/$tag.$effort.log" 2>&1 || code=$?
      verdict=$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["lec"]["verdict"])' "$WORK/out/$tag.$effort.json" 2> /dev/null || echo none)
      case "$want.$effort.$verdict.$code" in
        pass.proof.proven-full.0 | pass.proof.proven-bounded.0 | pass.test.tested-sampled.0 | fail.*.refuted-cex.10) echo ok ;;
        *) echo "FAIL: $tag ($effort): $verdict, exit $code, expected $want" ;;
      esac > "$WORK/out/$tag.$effort.res"
    ) &
    running=$((running + 1))
    if [ "$running" -ge 8 ]; then
      wait -n || true
      running=$((running - 1))
    fi
  done
}
FREE=(--set formal.lec.impl_x=free)
# The structural shortcut would accept a design against itself unread.
SOLVE=(--set formal.lec.semdiff=none)

# row NAME EXT: the unknown implementation against 0, 1 and `?`, and `?` against both.
row() {
  local w="$WORK/$1" f=top.$2
  lec "$1.free0" "$w/0/$f" "$w/x/$f" fail "${FREE[@]}"
  lec "$1.free1" "$w/1/$f" "$w/x/$f" fail "${FREE[@]}"
  lec "$1.freex" "$w/x/$f" "$w/x/$f" pass "${FREE[@]}" "${SOLVE[@]}"
  lec "$1.zero0" "$w/0/$f" "$w/x/$f" pass
  lec "$1.zero1" "$w/1/$f" "$w/x/$f" fail
  lec "$1.refx1" "$w/x/$f" "$w/1/$f" pass
}

gen mux 'assign z = e ? d : 4'"'"'b%%%%;'
gen part 'assign z = e ? d : 4'"'"'b10%%;'
gen net 'wire [3:0] n; assign z = e ? d : n;'
gen port 'kid k(.b(4'"'"'b%%%%), .c(d), .e(e), .y(z));'
gen memdata 'reg [3:0] m[0:3]; always @(posedge clk) if (rst) begin m[0] <= 0; m[1] <= 0; m[2] <= 0; m[3] <= 0; end
  else m[a[1:0]] <= e ? d : 4'"'"'b%%%%; assign z = m[a[3:2]];'
gen sync 'reg [3:0] r; always @(posedge clk) if (rst) r <= 4'"'"'b10%%; else if (e) r <= d; assign z = r;'
gen async 'reg [3:0] r; always @(posedge clk or posedge rst) if (rst) r <= 4'"'"'b10%%; else if (e) r <= d; assign z = r;'
gen reg_prp '  reg r:U4 = 0ub10%%
  z = r
  if e { r = d }'
gen mem_prp '  reg m:[4]U4:[reset_pin=false] = 0ub10%%
  z = m[a#[0..=1]]
  if e { m[a#[2..=3]] = d }'
gen rom_prp '  const m:[4]U4 = (1, 0ub10%%, 3, 0ub1100)
  z = m[a#[0..=1]]'
# An undriven net and an open child input are unknown without spelling it.
for v in 0 1; do sed -i.bak "s/wire \[3:0\] n;/wire [3:0] n = 4'b$v$v$v$v;/" "$WORK/net/$v/top.v"; done
sed -i.bak "s/\.b(4'bxxxx)/.b()/" "$WORK/port/x/top.v"
for v in 0 1 x; do
  echo 'module kid(input [3:0] b, input [3:0] c, input e, output [3:0] y); assign y = e ? c : b; endmodule' >> "$WORK/port/$v/top.v"
done
for name in mux part net port memdata sync async; do row $name v; done
for name in reg_prp mem_prp rom_prp; do row $name prp; done

# An unknown control: a latch gate, an active-low asynchronous reset, a reset from a register.
gen gate 'kid k(.g(1'"'"'b%), .c(d), .y(z)); endmodule
  module kid(input g, input [3:0] c, output reg [3:0] y); always @* if (g) y = c;'
gen rstn 'reg [3:0] r; wire n = 1'"'"'b%; always @(posedge clk or negedge n) if (!n) r <= 0; else r <= d; assign z = r;'
gen rstq 'reg [3:0] r; reg h; always @(posedge clk) h <= e ? a[0] : 1'"'"'b%;
  always @(posedge clk or posedge h) if (h) r <= 0; else r <= d; assign z = r;'
for name in gate rstn rstq; do
  w="$WORK/$name"
  lec "$name.free0" "$w/0/top.v" "$w/x/top.v" fail "${FREE[@]}"
  lec "$name.free1" "$w/1/top.v" "$w/x/top.v" fail "${FREE[@]}"
  lec "$name.freex" "$w/x/top.v" "$w/x/top.v" pass "${FREE[@]}" "${SOLVE[@]}"
  lec "$name.refx1" "$w/x/top.v" "$w/1/top.v" pass "${FREE[@]}"
done

# A wrong known bit of a partly unknown value never matches.
mkdir -p "$WORK/wrong"
sed "s/4'b10xx/4'b00xx/" "$WORK/sync/x/top.v" > "$WORK/wrong/sync.v"
sed "s/4'b10xx/4'b0011/" "$WORK/async/x/top.v" > "$WORK/wrong/async.v"
lec wrong_known "$WORK/sync/x/top.v" "$WORK/wrong/sync.v" fail
lec wrong_known_free "$WORK/sync/x/top.v" "$WORK/wrong/sync.v" fail "${FREE[@]}"
lec wrong_known_async "$WORK/async/x/top.v" "$WORK/wrong/async.v" fail

# Only the bits an unknown one reaches are unknown. three NAME REF GOOD BAD: GOOD resolves the unknown bits its own way,
# BAD gets a known bit wrong, and the reference with free unknown bits is still equivalent to itself.
three() {
  local name=$1 w="$WORK/$1" t text
  mkdir -p "$w"
  shift
  for t in ref good bad; do
    text=$1
    shift
    printf 'module top(input clk, input rst, input e, input [3:0] d, input [3:0] a, output [3:0] z);\n%s\nendmodule\n' "$text" > "$w/$t.v"
  done
  lec "$name.good" "$w/ref.v" "$w/good.v" pass
  lec "$name.bad" "$w/ref.v" "$w/bad.v" fail
  lec "$name.self" "$w/ref.v" "$w/ref.v" pass "${FREE[@]}" "${SOLVE[@]}"
}
LOW='wire [3:0] n; assign n[1:0] = a[1:0];' # n[3:2] is unknown
ANY='wire s;'                               # s is unknown
three bitsel "$LOW assign z = {3'b0, n[d[1:0]]};" "assign z = {3'b0, d[1] | a[d[0]]};" "assign z = {3'b0, d[1] | ~a[d[0]]};"
three shr "$LOW assign z = n >> d[1:0];" "assign z = {2'b0, a[1:0]} >> d[1:0];" "assign z = {2'b0, a[1:0]} >> d[1:0] | 4'b1000;"
three shl "$LOW assign z = n << d[1:0];" "assign z = {2'b11, a[1:0]} << d[1:0];" "assign z = {2'b11, a[1:0]} << d[1:0] | 4'b0001;"
three amount "$ANY assign z = e ? d >> s : d;" "assign z = d;" "assign z = e ? d : d >> 2;"
three muxsel "$ANY assign z = s ? {2'b10, d[1:0]} : {2'b11, d[1:0]};" "assign z = {1'b1, e, d[1:0]};" "assign z = {2'b01, d[1:0]};"
three muxarm "$ANY assign z = s ? d : a;" "assign z = e ? (d & a) : (d | a);" "assign z = {d[3:1], ~d[0]};"
three muxcase "$ANY reg [3:0] y; always @* case ({s, e}) 0: y = d; 1: y = a; 2: y = d ^ 4'b0011; default: y = a ^ 4'b1000; endcase assign z = y;" \
  "assign z = e ? {1'b0, a[2:0]} : {d[3:2], 2'b11};" "assign z = e ? a : ~d;"
three equal "$LOW assign z = {3'b0, n == d};" "assign z = {3'b0, a[1:0] == d[1:0]};" "assign z = 4'b1;"
three sum "$ANY assign z = s ? d + 4'd1 : d + 4'd3;" "assign z = d + 4'd1;" "assign z = d;"
# A read from an unknown address, and a clock whose gate is unknown while a[3] is 0.
MEM='wire [1:0] n; reg [3:0] m[0:3]; always @(posedge clk) if (e) m[a[1:0]] <= d;'
three readaddr "$MEM assign z = m[a[2] ? n : d[1:0]];" "$MEM assign z = m[d[1:0]];" "$MEM assign z = m[d[1:0] ^ {1'b0, ~a[2]}];"
three regaddr "$MEM reg [3:0] q; always @(posedge clk) q <= m[a[2] ? n : d[1:0]]; assign z = q;" \
  "$MEM reg [3:0] q; always @(posedge clk) q <= m[d[1:0]]; assign z = q;" "$MEM reg [3:0] q; always @(posedge clk) q <= m[a[1:0]]; assign z = q;"
REG='reg [3:0] r; always @(posedge g or posedge rst) if (rst) r <= 0; else r <= d; assign z = r;'
three andgate "wire n; wire g = clk & (a[3] ? e : n); $REG" "wire g = clk & e; $REG" "wire n; wire g = clk & (a[3] ? ~e : n); $REG"
LATCH='reg l; wire g = clk & l; always_latch if (!clk) l ='
three latchgate "wire n; $LATCH a[3] ? e : n; $REG" "$LATCH e; $REG" "$LATCH a[3] & ~e; $REG"

# Division by zero: an implementation divider returns anything, a reference one accepts anything.
P='module top(input [3:0] d, input [3:0] a, output [3:0] z, output [3:0] r);'
mkdir -p "$WORK/div"
echo "$P assign z = d / a; assign r = d % a; endmodule" > "$WORK/div/x.v"
echo "$P assign z = a == 0 ? 4'h0 : d / a; assign r = a == 0 ? 4'h0 : d % a; endmodule" > "$WORK/div/0.v"
echo "$P assign z = a == 0 ? 4'hf : d / a; assign r = a == 0 ? 4'hf : d % a; endmodule" > "$WORK/div/1.v"
lec div.zero0 "$WORK/div/0.v" "$WORK/div/x.v" pass
lec div.free0 "$WORK/div/0.v" "$WORK/div/x.v" fail "${FREE[@]}"
lec div.free1 "$WORK/div/1.v" "$WORK/div/x.v" fail "${FREE[@]}"
lec div.freex "$WORK/div/x.v" "$WORK/div/x.v" pass "${FREE[@]}" "${SOLVE[@]}"
wait

# Synthesis picks a value for each unknown bit. What the source is proven
# against must hold for that netlist too, which the 0 reading does not give.
"$LHD" synth "$WORK/mux/x/top.v" --top top --set synth.mapper=bsyn --set synth.liberty="$TECH/cells.lib" --emit "verilog:$WORK/net.v" \
  --workdir "$WORK/synth" > "$WORK/synth.log" 2>&1 || { echo "FAIL: synth"; tail -5 "$WORK/synth.log"; exit 1; }
"$LHD" pass liberty gensim "$TECH/cells.lib" --emit-dir "lg:$WORK/cells" --workdir "$WORK/gensim" > "$WORK/gensim.log" 2>&1 \
  || { echo "FAIL: gensim"; tail -5 "$WORK/gensim.log"; exit 1; }
lec netlist.x "$WORK/mux/x/top.v" "$WORK/net.v" pass --lib "lg:$WORK/cells" "${FREE[@]}"
for v in 0 1; do
  code=0
  "$LHD" lec --ref "$WORK/mux/$v/top.v" --impl "$WORK/net.v" --lib "lg:$WORK/cells" --top top --set formal.effort=proof --set formal.simfail=false \
    --workdir "$WORK/netlist.$v" > "$WORK/netlist.$v.log" 2>&1 || code=$?
  echo "$code" >> "$WORK/netlist.codes"
done
grep -qx 10 "$WORK/netlist.codes" || { echo "FAIL: one netlist cannot match both references"; exit 1; }

# Induction alone never proves a defined reference against a free value.
code=0
"$LHD" lec --ref "$WORK/reg_prp/0/top.prp" --impl "$WORK/reg_prp/x/top.prp" --top top --set formal.effort=proof --set formal.engine=ind \
  "${FREE[@]}" --workdir "$WORK/ind" --result-json "$WORK/ind.json" > "$WORK/ind.log" 2>&1 || code=$?
grep -q '"verdict": *"proven' "$WORK/ind.json" && { echo "FAIL: induction proved a free reset value"; exit 1; }

# The verdict cache keeps the two readings apart, whichever ran first.
one_cache() {
  local want=$1 mode=$2 code=0
  "$LHD" lec --ref "$WORK/mux/0/top.v" --impl "$WORK/mux/x/top.v" --top top --set formal.effort=proof --set formal.simfail=false \
    --set formal.lec.impl_x="$mode" --workdir "$WORK/cache" > "$WORK/cache.log" 2>&1 || code=$?
  [ "$code" = "$want" ] || { echo "FAIL: impl_x=$mode in a shared workdir: exit $code, expected $want"; tail -5 "$WORK/cache.log"; exit 1; }
}
for turn in 1 2; do
  one_cache 0 zero
  one_cache 10 free
done

# The counterexample names the free values apart from the inputs.
grep -q "undefined implementation values.*impl_x0=" "$WORK/out/mux.free0.proof.log" || { echo "FAIL: the witness hides the free value"; exit 1; }
grep -q "undefined implementation values.*impl_x0=" "$WORK/out/reg_prp.free0.proof.log" || { echo "FAIL: the BMC witness hides the free value"; exit 1; }

# Settings that would not mean what they say.
for bad in "formal.lec.impl_x=one" "formal.lec.impl_x=free --set formal.lec.gold_x=zero" "formal.lec.impl_x=free --set formal.lec.box_model=uf"; do
  code=0
  # shellcheck disable=SC2086  # two settings in one word
  "$LHD" lec --ref "$WORK/mux/0/top.v" --impl "$WORK/mux/x/top.v" --top top --set $bad --workdir "$WORK/bad" > "$WORK/bad.log" 2>&1 || code=$?
  { [ "$code" != 0 ] && [ "$code" != 10 ] && grep -q "formal.lec.impl_x" "$WORK/bad.log"; } || { echo "FAIL: accepted --set $bad"; exit 1; }
done
wait

failed=$(grep -hv '^ok$' "$WORK"/out/*.res || true)
[ -z "$failed" ] || { echo "$failed"; exit 1; }
echo "lec_impl_x_test: PASSED ($(ls "$WORK"/out/*.res | wc -l) verdicts)"
