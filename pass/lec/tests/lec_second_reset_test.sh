#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# The second reset of a bounded check (formal.lec.second_reset, on by itself under formal.phase=full), on small pairs. An equal
# pair must stay proven whatever kind of reset it has, a lost reset must be refuted, and the headline must say what was checked.
# lec_phase_test.sh covers the phases themselves.

set -u

LHD=./bazel-bin/lhd/lhd
if [ ! -x "$LHD" ]; then
  if [ -x ./lhd/lhd ]; then LHD=./lhd/lhd; else
    echo "FAIL: could not find the lhd binary in $(pwd)"; exit 1; fi
fi

WORK="${TEST_TMPDIR:-/tmp/lecsecond}"
mkdir -p "$WORK"
fail=0

# pair <name> <ports> <reference body> <implementation body>: the clock and `rst` are always there.
pair() {
  printf 'module d(input clk, input rst, %s);\n%s\nendmodule\n' "$2" "$3" > "$WORK/$1_ref.v"
  printf 'module d(input clk, input rst, %s);\n%s\nendmodule\n' "$2" "$4" > "$WORK/$1_impl.v"
}
# run <case> <pair> <wanted verdict> <text the log must have, or -> [--set args]: in the background, read by `finish`.
cases=()
run() {
  local tag=$1 pair=$2
  cases+=("$tag|$3|$4")
  shift 4
  $LHD lec --set formal.simfail_run=false --set lhd.jobs=2 --impl "$WORK/${pair}_impl.v" --ref "$WORK/${pair}_ref.v" --top d "$@" \
       --workdir "$WORK/w_$tag" > "$WORK/$tag.log" 2>&1 &
}
finish() {
  wait
  local c tag want text got
  for c in "${cases[@]}"; do
    IFS='|' read -r tag want text <<<"$c"
    got=$(grep -aoE "^lec: 'd' [A-Z]+-[a-z]+" "$WORK/$tag.log" | tail -1 | sed "s/.* //")
    [ -n "$got" ] || got=$(grep -aoE '"class":"[a-z]+"' "$WORK/$tag.log" | head -1)
    case "$got" in
      $want) echo "ok: $tag -> $got" ;;
      *) echo "FAIL: $tag -> got '$got', want '$want'"; fail=1 ;;
    esac
    if [ "$text" != - ] && ! grep -aqF -- "$text" "$WORK/$tag.log"; then echo "FAIL: $tag does not say '$text'"; fail=1; fi
  done
  cases=()
}
full=(--set formal.phase=full)
bmc=(--set formal.engine=bmc)
second=(--set formal.lec.second_reset=true)
all_checked="exhaustive over inputs; deeper cycles are not checked"

# An asynchronous reset shows in the step that asserts it: on an output, as an enable, and through a reset synchronizer.
port='input we, input [3:0] wd, output [3:0] y'
m_async='reg [3:0] m; always @(posedge clk or posedge rst) if (rst) m <= 4'"'"'hA; else if (we) m <= wd;'
pair amux "$port" "$m_async assign y = m;" "$m_async assign y = rst ? 4'hA : m;"
valid='reg v; always @(posedge clk or posedge rst) if (rst) v <= 0; else v <= we;'
pair vgate "$port" "$valid reg [3:0] m; assign y = m; always @(posedge clk) if (v) m <= wd;" \
     "$valid reg [3:0] n; assign y = ~n; always @(posedge clk) if (v & !rst) n <= ~wd;"
sync='reg s1, s2; always @(posedge clk or posedge rst) if (rst) begin s1 <= 1; s2 <= 1; end else begin s1 <= 0; s2 <= s1; end'
m_r='reg [3:0] m; assign y = m; always @(posedge clk or posedge r) if (r) m <= 4'"'"'hA; else if (we) m <= wd;'
pair synchr "$port" "$sync wire r = s2; $m_r" "$sync wire r = s2 | rst; $m_r"
# ...under a phase schedule (the first microstep of the reset is a rise), and across the two edges of the clock.
latch='reg [2:0] hl, f; always_latch if (clk) hl <= wd[2:0]; always_ff @(negedge clk) f <= hl; assign a = f;'
pair sched "$port, output [2:0] a" "$latch $valid reg [3:0] m; assign y = m; always @(posedge clk) if (v) m <= wd;" \
     "$latch $valid reg [3:0] m; assign y = m; always @(posedge clk) if (v && !rst) m <= wd;"
pair edges "$port" 'reg [3:0] a; always @(posedge clk) if (we) a <= wd;
  reg [3:0] b; always @(negedge clk or posedge rst) if (rst) b <= 3; else if (we) b <= a; assign y = b;' \
     'reg [3:0] an; always @(posedge clk) if (we) an <= ~wd;
  reg [3:0] bn; always @(negedge clk or posedge rst) if (rst) bn <= 12; else if (we) bn <= an; assign y = rst ? 4'"'"'d3 : ~bn;'
# ...also when the implementation copies such a register and folds the synchronous reset of another one into its logic.
pair copies "$port" "$m_async reg [3:0] s; always @(posedge clk) if (rst) s <= 4; else s <= wd; assign y = m ^ s;" \
     "reg [3:0] m1, m2; always @(posedge clk or posedge rst) if (rst) m1 <= 10; else if (we) m1 <= wd;
  always @(posedge clk or posedge rst) if (rst) m2 <= 10; else if (we) m2 <= wd;
  reg [3:0] t; always @(posedge clk) t <= ({4{rst}} & 4'd4) | (~{4{rst}} & wd); assign y = {m1[3:2], rst ? 2'd2 : m2[1:0]} ^ t;"
# ...and when a renamed one is synchronous in the reference: the LEC takes the two kinds as equal (lec.md).
pair kinds "$port" "$m_async reg [3:0] s; always @(posedge clk) if (rst) s <= 4; else s <= wd; assign y = m ^ s;" \
     "reg [3:0] mn; always @(posedge clk or posedge rst) if (rst) mn <= 5; else if (we) mn <= ~wd;
  reg [3:0] sn; always @(posedge clk or posedge rst) if (rst) sn <= 11; else sn <= ~wd; assign y = mn ^ sn;"
for p in amux vgate synchr sched edges copies kinds; do run "$p" $p "PROVEN-*" "$all_checked" "${bmc[@]}" "${full[@]}" --set formal.effort=proof; done

# A difference that only an asserted reset shows, with renamed registers of both kinds and a phase schedule.
pair both_kinds "input arst, $port, output [2:0] a" "$latch $m_async reg [3:0] s; always @(posedge clk or posedge arst) if (arst) s <= 4'bxxxx; else s <= wd;
  assign y = s ^ (m & {4{rst}});" "$latch reg [3:0] mn; always @(posedge clk or posedge rst) if (rst) mn <= 5; else if (we) mn <= ~wd;
  reg [3:0] sn; always @(posedge clk or posedge arst) if (arst) sn <= 11; else sn <= ~wd; assign y = ~sn | (~mn & {4{rst}});"
run both_kinds both_kinds "REFUTED-cex" - "${bmc[@]}" "${second[@]}"

# A lost asynchronous reset, one of two: only an assertion of `warm` alone shows it.
two='input warm, input we, input [3:0] wd, output [3:0] y'
two_ref='wire r = rst | warm; reg [3:0] m; assign y = m; always @(posedge clk or posedge r) if (r) m <= 4'"'"'hA; else if (we) m <= wd;'
two_impl='reg [3:0] m; assign y = m; always @(posedge clk or posedge rst) if (rst) m <= 4'"'"'hA; else if (we) m <= wd;'
pair two "$two" "$two_ref" "$two_impl"
latch2='reg [2:0] ll, f; always_latch if (!clk) ll <= wd[2:0]; always_ff @(posedge clk) f <= ll; assign a = f;'
pair two_sched "$two, output [2:0] a" "$latch2 $two_ref" "$latch2 $two_impl"
for p in two two_sched; do run "$p" $p "REFUTED-cex" - "${full[@]}" --set formal.reset=rst,warm; done

# An asynchronous reset against a register without one: under a phase schedule the steps of the second reset are not compared.
pair early "$port, output [2:0] a" "$latch2 $m_async assign y = m;" \
     "$latch2 reg [3:0] m; always @(posedge clk) if (rst) m <= 4'hA; else if (we) m <= wd; assign y = m;"
run early early "PROVEN-*" "part of a second reset and deeper cycles are not checked" "${bmc[@]}" "${full[@]}"
# ...and the design above such a pair repeats what its headline says.
for s in ref impl; do
  { sed 's/^module d(/module child(/' "$WORK/early_$s.v"
    echo "module d(input clk, input rst, $port, output [2:0] a); child u(.clk(clk), .rst(rst), .we(we), .wd(wd), .y(y), .a(a)); endmodule"
  } > "$WORK/early_top_$s.v"
done
run early_top early_top "PROVEN-*" "part of a second reset and deeper cycles are not checked" "${bmc[@]}" "${full[@]}"

# A reset to x allows any value in the implementation after every reset; the writes are still compared.
x_ref='reg [3:0] m; assign y = m; always @(posedge clk) if (rst) m <= 4'"'"'bxxxx; else if (we) m <= wd;'
x_bits="4'bxxxx" three="4'd3"
pair x "$port" "$x_ref" "${x_ref/$x_bits/$three}"
pair x_bad "$port" "$x_ref" "reg [3:0] m; assign y = m; always @(posedge clk) if (rst) m <= 3; else if (we) m <= ~wd;"
run x x "PROVEN-*" - "${full[@]}"
run x_bad x_bad "REFUTED-cex" - "${full[@]}"

# A register that only the implementation resets, and what the next register captures from it in the second reset.
u_ref='reg [3:0] u, p; assign y = rst ? 0 : p; always @(posedge clk) p <= u; always @(posedge clk)'
pair capture "$port" "$u_ref u <= u + 1;" "$u_ref if (rst) u <= 5; else u <= u + 1;"
run capture capture "PROVEN-*" - "${bmc[@]}" "${full[@]}"

# A register stored inverted starts the first stage of phase=full at its own reset value.
pair inv "$port" 'reg [3:0] c; assign y = c; always @(posedge clk) if (rst) c <= 0; else c <= c + wd;' \
     'reg [3:0] c; assign y = ~c; always @(posedge clk) if (rst) c <= 15; else c <= c - wd;'
pair inv_bad "$port" 'reg [3:0] c; assign y = c; always @(posedge clk) if (rst) c <= 0; else c <= c + wd;' \
     'reg [3:0] c; assign y = ~c; always @(posedge clk) if (rst) c <= 14; else c <= c - wd;'
run inv inv "PROVEN-*" - "${bmc[@]}" "${full[@]}"
run inv_bad inv_bad "REFUTED-cex" - "${bmc[@]}" "${full[@]}"

# An assumption that excludes a second reset: the first steps still count, for an equal pair and for a different one.
once='reg [3:0] t = 0; always @(posedge clk) if (t != 15) t <= t + 1; always_comb assume (!(t > 2 && rst));'
pair once "$port" "$once reg [3:0] m; assign y = m; always @(posedge clk) if (rst) m <= 10; else m <= wd;" \
     "$once reg [3:0] n; assign y = ~n; always @(posedge clk) if (rst) n <= 5; else n <= ~wd;"
pair once_bad "$port" "$once reg [3:0] m; assign y = m; always @(posedge clk) if (rst) m <= 10; else m <= wd;" \
     "$once reg [3:0] m; assign y = m; always @(posedge clk) if (rst) m <= 10; else m <= t == 4 ? ~wd : wd;"
run once once "PROVEN-*" "assumptions exclude a reset" "${bmc[@]}" "${second[@]}"
run once_bad once_bad "REFUTED-cex" - "${bmc[@]}" "${second[@]}"
finish

# Sampling does not run a second reset: asking for one without an effort proves, with a sampled effort it is an error.
run effort_unset amux "PROVEN-*" "$all_checked" "${second[@]}"
run effort_test amux '"class":"usage"' - "${second[@]}" --set formal.effort=test
run bad_value amux '"class":"usage"' - --set formal.lec.second_reset=maybe
finish

if [ $fail -ne 0 ]; then echo "lec_second_reset_test: FAILED"; exit 1; fi
echo "lec_second_reset_test: PASSED"
exit 0
