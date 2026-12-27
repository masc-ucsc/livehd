#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# What no lgcheck stage may prove: a design without a 0/1 solution (every query
# about it is vacuously true), an implementation with an x where the reference
# has a value (state without a power-on value, a net nobody drives, a division
# by zero), registers that read or gate their own clock, and
# pairs that look right only by their names.
#
# $1 is the way to read the pairs: split (slang, with --normalize_split_ports),
# slang or verilog. The nets get other names in each, so other stages prove.
#
# Verdict discipline: rc 0 = proven, 1 = refuted, 2 = inconclusive.
#   differ: never proven
#   refute: refuted
#   equal : proven; each is a close and correct relative of the pairs before it
#   odd   : equal too, but no engine has to see it: never refuted
set -u
mode="${1:-split}"
case "$mode" in
split) READ="--gold_reader slang --gate_reader slang --normalize_split_ports" ;;
slang) READ="--gold_reader slang --gate_reader slang" ;;
verilog) READ="--gold_reader verilog --gate_reader verilog" ;;
*) echo "unknown mode: $mode" >&2; exit 2 ;;
esac
W="${TEST_TMPDIR:-/tmp/lgcheck_proof_soundness_$$}"
mkdir -p "$W"
LGCHECK="${LGCHECK:-$PWD/inou/yosys/lgcheck}"
YOSYS_ABS="${YOSYS_ABS:-$PWD/inou/yosys/yosys2}"
fail() { echo "FAIL: $*" >&2; exit 1; }

PORTS='input clk, input clk2, input rst, input en, input en2, input [1:0] d, output [1:0] q, output [1:0] qm'
cases=()
# Give each Bazel job one comparison at a time. A direct run keeps the
# original eight workers and checks every pair.
shards=${TEST_TOTAL_SHARDS:-1}
shard=${TEST_SHARD_INDEX:-0}
if [ -n "${TEST_SHARD_STATUS_FILE:-}" ]; then
  touch "$TEST_SHARD_STATUS_FILE" || exit 1
fi
next_pair=0
check_helpers=false
pair() {  # pair <differ|refute|equal|odd> <name> <reference body> <implementation body> [text before both modules]
  (( next_pair++ % shards == shard )) || return 0
  local c="$1.$2"
  [ "$c" != equal.copy_same_start ] || check_helpers=true
  mkdir -p "$W/$c"
  printf '%s\nmodule dut(%s);\n%s\nendmodule\n' "${5:-}" "$PORTS" "$3" >"$W/$c/ref.v"
  printf '%s\nmodule dut(%s);\n%s\nendmodule\n' "${5:-}" "$PORTS" "$4" >"$W/$c/impl.v"
  cases+=("$c")
  run_check "$W/$c" "$LGCHECK"
}
run_check() {
  if (( shards > 1 )); then
    check "$@"
  else
    check "$@" &
    [ $((${#cases[@]} % 8)) -ne 0 ] || wait
  fi
}
check() {  # check <directory> <lgcheck>
  # shellcheck disable=SC2086  # READ is a list of options
  (cd "$1" && LGCHECK_EQUIV_TIMEOUT="${LGCHECK_BUDGET:-100}" LGCHECK_BMC_STEPS=6 "$2" --yosys "$YOSYS_ABS" --top dut $READ \
    --reference ref.v --implementation impl.v >log 2>&1; echo $? >rc)
}

# A register with an enable and the same one behind a clock gate: stage 1e. REG0/ICG0 start at 0, REGX/ICGX nowhere.
GATE='reg l; always @* if (!clk) l = en; wire g = clk & l;'
REG='reg [1:0] r; always @(posedge clk or posedge rst) if (rst) r <= 0; else if (en) r <= d; assign q = r;'
ICG="$GATE reg [1:0] r; always @(posedge g or posedge rst) if (rst) r <= 0; else r <= d; assign q = r;"
REGX='reg [1:0] r; always @(posedge clk) if (en) r <= d; assign q = r;'
ICGX="$GATE reg [1:0] r; always @(posedge g) r <= d; assign q = r;"
REG0="$REGX initial r = 0;"
ICG0="$ICGX initial r = 0;"

# Loops: through an asynchronous control, through a latch, and plain ones.
TICK='reg p; always @(posedge clk or posedge p) if (p) p <= 0; else p <= 1; assign qm = {2{p}};'
pair differ self_clearing_flop "$TICK reg [1:0] c; always @(posedge clk or posedge rst) if (rst) c <= 0; else c <= c + d; assign q = c;" \
  "$TICK reg [1:0] c; always @(posedge clk or posedge rst) if (rst) c <= 0; else c <= c - d; assign q = c;"
UPDN='reg up, dn; assign q = {up, dn}, qm = 0; always @(posedge clk or posedge c) if (c) up <= 0; else up <= 1;
  always @(posedge clk2 or posedge c) if (c) dn <= 0; else dn <= 1;'
pair differ phase_detector "wire c = rst | (up & dn); $UPDN" "wire c = rst; $UPDN"
pair differ latch_closes_itself "$REG reg p; assign qm = {1'b0, p}; always @* if (rst) p = 0; else if (en2 & ~p) p = 1;" "$ICG assign qm = 0;"
pair differ ring "$REG assign qm = 0;" "$ICG wire o; assign o = ~o; assign qm = {2{o}};"
pair differ feedback "$REG assign qm = {2{en2 & d[0]}};" "$ICG wire o; assign o = o ^ d[0]; assign qm = {2{o & ~d[0] & d[0]}};"
pair differ cyclic_clock "$REG assign qm = 0;" "wire g, gn; assign g = ~gn; assign gn = ~g; reg [1:0] r; assign q = r, qm = 0;
  always @(posedge g or posedge rst) if (rst) r <= 0; else r <= d;"
pair differ two_drivers "$REG assign qm = {2{d[0] ^ d[1]}};" "$ICG wire y; and u1(y, d[0], en2); and u2(y, d[1], en2);
  assign qm = {2{en2 ? (y & ~d[0]) : (d[0] ^ d[1])}};"
UNREAD="${TICK/\{2\{p\}\}/0}"
pair differ unread_loop "$REG $UNREAD" "$GATE $UNREAD reg [1:0] r; always @(posedge g or posedge rst) if (rst) r <= 0; else r <= d + 1; assign q = r;"
pair equal unread_loop "$REG $UNREAD" "$ICG $UNREAD"
WORD='wire [1:0] w; assign w[0] = d[0]; assign w[1] = w[0] ^ d[1]; assign qm = w;'
pair equal word_loop "$REG $WORD" "$ICG $WORD"
SYNC='reg [1:0] s; always @(posedge clk or posedge rst) if (rst) s <= 3; else s <= {s[0], 1'"'b0"'}; assign q = s;
  reg [1:0] c; always @(posedge clk2 or posedge s[1]) if (s[1]) c <= 0; else'
pair equal synchronized_reset "$SYNC if (en) c <= c + d; assign qm = c;" "$SYNC c <= en ? d + c : c; assign qm = c;"
pair differ two_constants "$REG assign qm = 0;" "$REG wire y; assign y = 1'b1; assign y = 1'b0; assign qm = {2{y}};"
pair differ two_constants_read_as_1 "$REG assign qm = 3;" "$REG wire y; assign y = 1'b1; assign y = 1'b0; assign qm = {2{y}};"
pair odd two_constants_reference "$REG assign qm = 0; assign qm = 3;" "$REG assign qm = 3;"

# Two names of one net are two pairs. Together they may close a loop, or cost a register its own pair.
FLOP='reg [1:0] r; assign qm = 0; always @(posedge clk) if (rst) r <= 0; else if (en)'
pair refute output_on_the_register "$FLOP r <= d; assign q = r;" "$FLOP r <= {2{d[0]}}; wire [1:0] n = ~r; assign q = ~n;"
pair equal output_on_the_register "$FLOP r <= d; assign q = r;" "$FLOP r <= d; wire [1:0] n = ~r; assign q = ~n;"
pair refute lost_inverter 'reg [1:0] r; always @(negedge clk) r <= d; assign q = ~r, qm = 0;' 'reg [1:0] r; always @(negedge clk) r <= d; assign q = r, qm = 0;'
HELD='reg a; always @(negedge clk) if (rst) a <= 1; else a <= ~en2; assign qm = 0;'
pair refute held_at_its_start "$HELD reg s; initial s = 1; always @(posedge clk) if (rst) s <= 1; else if (en) s <= s; assign q = {2{~(a & s)}};" \
  "$HELD assign q = {2{a}};"
pair refute merged_into_a_loop 'wire [1:0] t = (q & {2{en}}) | (q & {2{~en}}); assign q = ~d, qm = ~t;' 'assign q = ~d, qm = q;'
pair equal merged_without_a_loop 'wire [1:0] t = (q & {2{en}}) | (q & {2{~en}}); assign q = ~d, qm = ~t;' 'assign q = ~d, qm = ~q;'

# Implementation state that is on no pair, or paired with something that is no register.
SWAP='reg m, n; always @(posedge clk2) begin m <= n; n <= m; end'
pair differ state_from_nowhere "$REG assign qm = r;" "$ICG $SWAP assign qm = r ^ {m, n};"
pair equal state_unused "$REG assign qm = r;" "$ICG $SWAP assign qm = r ^ ({m, n} & 2'b0);"
pair differ never_loaded "$REG assign qm = d;" "$ICG reg k; always @* if (!clk) k = 0; wire h = clk & k;
  reg [1:0] dead; always @(posedge h) dead <= r; assign qm = en2 ? dead : d;"
pair differ copy_without_start "$REG0 assign qm = r;" "$ICG0 reg [1:0] c; always @(posedge g) c <= d; assign qm = c;"
pair equal copy_same_start "$REG0 assign qm = r;" "$ICG0 reg [1:0] c; initial c = 0; always @(posedge g) c <= d; assign qm = c;"
pair equal copy_both_unknown "$REGX assign qm = r;" "$ICGX reg [1:0] c; always @(posedge g) c <= d; assign qm = c;"
pair differ copies_unknown_xor "$REGX assign qm = 0;" "$REGX reg [1:0] c; always @(posedge clk) if (en) c <= d; assign qm = c ^ r;"
pair differ inverted_start "$REG0 wire [1:0] y = ~r; assign qm = y;" "$ICG0 reg [1:0] y; initial y = 1; always @(posedge g) y <= ~d; assign qm = y;"
pair equal inverted_same_start "$REG0 wire [1:0] y = ~r; assign qm = y;" "$ICG0 reg [1:0] y; initial y = 3; always @(posedge g) y <= ~d; assign qm = y;"
pair differ loads_one_constant "$REG assign qm = 1;" "$ICG reg k; always @(posedge clk2) if (en2) k <= 1; assign qm = {1'b0, k};"
pair equal starts_at_the_constant "$REG assign qm = 1;" "$ICG reg k; initial k = 1; always @(posedge clk2) if (en2) k <= 1; assign qm = {1'b0, k};"
pair differ name_of_a_wire "$REG0 wire [1:0] \\dut.bad = d & {2{en2}}; assign qm = \\dut.bad ;" \
  "$ICG0 reg [1:0] bad; initial bad = 3; always @(posedge clk) bad <= {bad[0], bad[1]}; assign qm = (d & {2{en2}}) ^ (|bad);"
HOLD="reg m; assign q = d ^ {1'b0, m}, qm = 0; always @(posedge clk)"
pair differ hold_without_reset "$HOLD if (rst) m <= 0; else m <= m;" "$HOLD m <= m;"
pair equal hold_with_reset "$HOLD if (rst) m <= 0; else m <= m;" "$HOLD m <= m & ~rst;"

# An x of the implementation is no value, an x of the reference is any.
pair differ x_choice "$REGX assign qm = d;" "$REGX assign qm = en2 ? d : 2'bx;"
pair equal x_choice_reference "$REGX assign qm = en2 ? d : 2'bx;" "$REGX assign qm = d;"
TWOX="$REGX wire [1:0] u = en2 ? d : 2'bx, v = en2 ? d : 2'bx;"
pair differ x_twice "$REGX assign qm = 0;" "$TWOX assign qm = u ^ v;"
pair differ x_twice_compared "$REGX assign qm = 1;" "$TWOX assign qm = u == v;"
MEM='reg [1:0] m [0:1], n [0:1]; initial begin m[0] = 0; m[1] = 0; n[0] = 0; n[1] = 0; end'
pair differ x_twice_stored "$MEM always @(posedge clk) m[rst] <= en ? d : 2'bx; assign q = m[en2], qm = 0;" \
  "$MEM always @(posedge clk) begin m[rst] <= en ? d : 2'bx; n[rst] <= en ? d : 2'bx; end assign q = m[en2], qm = m[en2] ^ n[en2];"
pair equal x_not_stored "$MEM always @(posedge clk) if (en) m[rst] <= d; assign q = m[en2], qm = 0;" \
  "$MEM always @(posedge clk) if (en) n[rst] <= d; assign q = n[en2], qm = 0;"
pair differ undriven "$ICG assign qm = 0;" "$REG wire [1:0] u; assign qm = u;"
pair differ zero_divisor "$REGX assign qm = d == 0 ? 3 : r / d;" "$REGX assign qm = r / d;"
pair equal zero_divisor_reference "$REGX assign qm = r / d;" "$REGX assign qm = r / d;"
pair differ reads_x "$REGX assign qm = {2{r === 2'bx}};" "$REGX assign qm = 0;"
V='wire [2:0] v = {d, en};'
pair equal compares_exactly "$REG wire t = d === 2'b01; assign qm = {2{t}};" "$ICG assign qm = {2{d[0] & ~d[1]}};"
pair refute compares_exactly "$REG wire t = d === 2'b01; assign qm = {2{t}};" "$ICG assign qm = {2{d[0]}};"
pair equal name_ends_in_cell "$REG wire [1:0] row_cell; assign row_cell = d; assign qm = row_cell;" "$ICG wire [1:0] row_cell; assign row_cell = d; assign qm = row_cell;"
pair differ select_outside "$REGX $V assign qm = d == 3 ? 0 : v[d];" "$REGX $V assign qm = v[d];"
pair equal select_outside_reference "$REGX $V assign qm = v[d];" "$REGX $V assign qm = d == 3 ? en : v[d];"
pair differ z_of_a_constant "$REGX assign qm = 0;" "$REGX assign qm = 2'bz;"
LOAD="${REG/<= d/<= w} assign qm = 0; wire [1:0] w = en2 ? d :"
pair differ z_loaded "$LOAD 0;" "$LOAD 2'bz;"
pair odd z_reference "$REGX assign qm = en2 ? d : 2'bz;" "$REGX assign qm = d;"
ONES='reg [1:0] m [0:1]; always @(posedge clk) if (en) m[rst] <= 3;'
pair differ word_never_written "$REGX assign qm = 3;" "$REGX $ONES assign qm = m[en2];"
THREE='reg [1:0] m [0:2]; always @(posedge clk) begin if (en) m[{en2, 1'"'b0"'}] <= d; if (rst) m[{en2, 1'"'b1"'}] <= 1; end assign q = 0;'
pair odd word_behind_the_last "$THREE assign qm = m[d];" "$THREE wire [1:0] a = d; assign qm = m[a];"
pair differ word_missing "${THREE/0:2/0:3} assign qm = m[d];" "$THREE assign qm = m[d];"
pair equal word_starts_written "$REGX assign qm = 3;" "$REGX $ONES initial begin m[0] = 3; m[1] = 3; end assign qm = m[en2];"
# The bounded check may not choose a value for an x of the reference either.
LOADED="$REG reg v; always @(posedge clk) if (en2) v <= 1; assign qm = {2{v}};"
LGCHECK_BMC_ONLY=1 pair odd unknown_until_loaded "$LOADED" "${LOADED/reg v;/reg v; initial v = 0;}"
LGCHECK_BMC_ONLY=1 pair refute known_until_loaded "${LOADED/reg v;/reg v; initial v = 1;}" "${LOADED/reg v;/reg v; initial v = 0;}"
pair odd unknown_select 'reg r; always @(posedge clk) r <= 1'"'bx"'; assign q = r ? d : 0, qm = 0;' 'assign q = d, qm = 0;'
pair refute known_select 'reg r; always @(posedge clk) r <= rst; assign q = r ? d : 0, qm = 0;' 'assign q = d, qm = 0;'

# A loop variable is no register, whoever writes it.
LOOPS='integer i; reg [1:0] m [0:1]; always @(posedge clk or posedge rst) if (rst) for (i = 0; i < 2; i = i + 1) m[i] <= 0; else if (en) m[en2] <= d;
  assign q = m[0]; reg [1:0] p; assign qm = p; always @* for (i = 0; i < 2; i = i + 1) p[i] ='
pair equal shared_loop_variable "$LOOPS m[1][i];" "$LOOPS ~(~m[1][i]);"
pair refute shared_loop_variable "$LOOPS m[1][i];" "$LOOPS m[1][0];"

# Models that need something the designs do not promise.
pair differ clock_as_enable 'reg [1:0] r; always @(posedge clk) if (en ^ clk) r <= d; assign q = r, qm = 0;' \
  'reg l; always @* if (!clk) l = en ^ clk; wire g = clk & l; reg [1:0] r; always @(posedge g) r <= d; assign q = r, qm = 0;'
OTHER='reg [1:0] r; assign q = r, qm = 0; always @(posedge clk or posedge rst) if (rst) r <= 0; else'
pair equal other_clock_as_enable "$OTHER if (en ^ clk2) r <= d;" "$OTHER r <= (en ^ clk2) ? d : r;"
pair differ name_of_the_model "reg [1:0] lgck_state0; initial lgck_state0 = 1; always @(posedge clk) if (en) lgck_state0 <= d; assign q = lgck_state0, qm = 0;" \
  "$GATE reg [1:0] lgck_state0; initial lgck_state0 = 2; always @(posedge g) lgck_state0 <= d; assign q = lgck_state0, qm = 0;"
pair differ no_body "$REG0 wire z; box b(d[0], z); assign qm = {2{z}};" "$REG0 wire z; box b(d[1], z); assign qm = {2{z}};" \
  '(* blackbox *) module box(input a, output z); endmodule'

# Clocks that start at a register. (Not here: data or an enable launched by the edge that also moves such a clock. The engines sample
# it before the instant, Verilog when the clock arrives. See clock_domains.py.)
pair differ stops_its_own_clock 'reg p; wire g = clk & ~p; always @(posedge g or posedge rst) if (rst) p <= 0; else p <= 1; assign q = 0, qm = {2{p}};' \
  'reg p; always @(posedge clk or posedge rst) if (rst) p <= 0; else p <= p; assign q = 0, qm = {2{p}};'
EN0='reg e; initial e = 0;'
R0='reg [1:0] r; initial r = 0; assign q = r, qm = 0;'
HALF="$EN0 $R0 always @(negedge clk) e <= en; wire g = clk & e;"
pair equal gated_by_the_other_edge "$HALF always @(posedge g) r <= d;" "$HALF always @(posedge g) r <= ~(~d);"
DIV='reg a, b, c; always @(posedge clk or posedge rst) if (rst) a <= 0; else a <= ~a;
  always @(posedge a or posedge rst) if (rst) b <= 0; else b <= ~b; assign q = {c, b}, qm = {2{a}}; always @(posedge b or posedge rst) if (rst) c <= 0; else'
pair equal ripple_counter "$DIV c <= ~c;" "$DIV c <= c ^ 1'b1;"
pair differ ripple_counter_reads_its_clock "$DIV c <= a;" "$DIV c <= ~a;"
pair equal latch_closed_at_the_edge "$GATE $R0 always @(posedge g) r <= {d[0], l};" "$GATE $R0 always @(posedge g) r <= {d[0], ~~l};"
pair refute latch_of_the_wrong_phase "$REG0 assign qm = 0;" "${GATE/!clk/clk} $R0 always @(posedge g) r <= d;"
LATE='reg v; always @(posedge clk or posedge rst) if (rst) v <= 0; else v <= ~v; reg l; always @* if (v) l = clk; assign qm = 0;'
pair differ latch_closes_late "$LATE assign q = {2{l & ~v & ~clk}};" "$LATE assign q = 0;"
# The second reset changes with en2, and once more when s changes. A cell with a set and a clear computes the value that its reset loads:
# en2 can clear s, never set it.
CHAIN="wire i = en2 ? d[0] : ~rst; reg s; wire o = en2 ? d[0] : s; reg [1:0] r; assign q = r, qm = {2{s}};
  always @(posedge clk or negedge o) if (!o) r <= 1; else r <= r + en;"
pair equal reset_after_reset "$CHAIN always @(posedge clk or negedge i) if (!i) s <= 0; else s <= 1;" \
  "$CHAIN wire set = 1'b1 == 1'b0, clear = i == 1'b0, any = set | clear; always @(posedge clk or posedge any) if (any) s <= set & ~clear; else s <= 1;"

RUNS="reg s; reg [1:0] r; assign q = r, qm = 0; always @(posedge clk or posedge rst) if (rst) s <= 0; else s <= 1;
  always @(posedge clk2 or posedge o) if (o) r <= 0; else r <= r + d;"
pair equal reset_held_by_its_input "wire o = rst | s; $RUNS" "wire o = ~(~rst & ~s); $RUNS"

# A bit that only the asynchronous branch writes is a register too: it has the reset value from then on.
ARST='always @(posedge clk or posedge rst) if (rst)'
KEPT="reg [1:0] r; assign q = r, qm = 0; $ARST r <= 3;"
pair refute reset_only_bit_lost "$KEPT else r[0] <= d[0];" "reg r; assign q = {1'b0, r}, qm = 0; $ARST r <= 1; else r <= d[0];"
pair equal reset_only_bit "$KEPT else r[0] <= d[0];" "$KEPT else r <= {r[1], d[0]};"
pair equal reset_only_register "$KEPT else r <= r; initial r = 0;" "$KEPT else if (1'b0) r <= 0; initial r = 0;"

# An asynchronous reset is a mux between a register and its net, and still the register must start alike.
AREG="reg [1:0] r; assign q = r; $ARST r <= 0; else if (en) r <= d;"
ACOPY="$AREG reg [1:0] c; $ARST c <= 0; else if (en) c <= d; assign qm ="
pair differ async_start_lost "$AREG assign qm = 0; initial r = 0;" "$ICG assign qm = 0;"
pair differ async_start_changed "$AREG assign qm = 0; initial r = 0;" "$ICG assign qm = 0; initial r = 2;"
pair equal async_start "$AREG assign qm = 0; initial r = 2;" "$ICG assign qm = 0; initial r = 2;"
pair differ async_copies_unknown "$AREG assign qm = 0;" "$ACOPY c ^ r;"
pair equal async_copy_both_unknown "$AREG assign qm = r;" "$ACOPY c;"
pair equal async_copies_start_alike "$AREG assign qm = r;" "$ACOPY c; initial r = 1; initial c = 1;"
pair equal async_copies_reference "$ACOPY c;" "$AREG assign qm = r;"

# A net that is a clock and data: clk2fflogic samples it twice, from other levels at power-on.
SYNC='reg s1, s2, v; always @(posedge clk or posedge rst) if (rst) {s2, s1} <= 3; else {s2, s1} <= {s1, 1'"'b0"'};
  always @(posedge clk or posedge s2) if (s2) v <= 0; else v <= ~v;'
RSYNC="$SYNC reg o, c; assign q = {o, c}, qm = 0; always @(posedge v or posedge s2) if (s2) {o, c} <= 0; else"
pair equal reset_synchronizer "$RSYNC {o, c} <= {~c, d[0]};" "$RSYNC begin c <= d[0]; o <= !c; end"
pair refute reset_synchronizer "$RSYNC {o, c} <= {~c, d[0]};" "$RSYNC begin c <= d[0]; o <= c; end"
SAMPLE="$SYNC reg [1:0] r; assign q = r, qm = {2{s}}; always @(posedge v or posedge rst) if (rst) r <= 0; else r <= d; reg s; always @(posedge clk) s <= v;"
pair equal clock_as_data "$SAMPLE initial s = 0;" "$SAMPLE initial s = 1'b0;"
pair differ clock_as_data_start "$SAMPLE initial s = 0;" "$SAMPLE initial s = 1;"
pair differ clock_as_data_unknown "$SAMPLE initial s = 1;" "$SAMPLE"

# The index of a word is a product when the vector is unpacked by hand.
WORDS='reg [7:0] w; always @(posedge clk) if (rst) w <= 0; else if (en) w <= {w[5:0], d}; assign q = w[1:0];'
pair equal index_is_a_product "$WORDS assign qm = w[d * 2 +: 2];" "$WORDS wire [7:0] t = w >> {d, 1'b0}; assign qm = t[1:0];"
pair differ index_product_outside "$WORDS assign qm = d == 3 ? 0 : w[d * 3 +: 2];" "$WORDS assign qm = w[d * 3 +: 2];"

# Keep the control checks with the pair that supplies their input files.
if "$check_helpers"; then
  # An input with fewer bits is a setup failure. An output with fewer is not, its value counts (but the split adapter takes no other width).
  mkdir -p "$W/input_width" "$W/output_width"
  printf 'module dut(input [1:0] a, output [1:0] q); assign q = {1'"'b0"', ^a}; endmodule\n' >"$W/input_width/ref.v"
  printf 'module dut(input a, output [1:0] q); assign q = a; endmodule\n' >"$W/input_width/impl.v"
  printf 'module dut(input a, output [1:0] q); assign q = {1'"'b0"', a}; endmodule\n' >"$W/output_width/ref.v"
  printf 'module dut(input a, output q); assign q = a; endmodule\n' >"$W/output_width/impl.v"
  run_check "$W/input_width" "$LGCHECK"
  run_check "$W/output_width" "$LGCHECK"
  # A helper that says nothing is no answer.
  for helper in power_on clock_domains; do
    mkdir -p "$W/$helper/scripts"
    cp "$(dirname "$LGCHECK")"/*.py "$LGCHECK" "$W/$helper/scripts/"
    chmod -R u+w "$W/$helper/scripts"
    : >"$W/$helper/scripts/$helper.py"
    cp "$W/equal.copy_same_start/"*.v "$W/$helper/"
    run_check "$W/$helper" "$W/$helper/scripts/lgcheck"
  done
fi
wait
bad=0
for c in "${cases[@]}"; do
  rc=$(cat "$W/$c/rc")
  echo "$c rc=$rc $(grep -o '^[0-9a-z]*\.Successfully' "$W/$c/log")"
  case "$c.$rc" in
  equal.*.0 | differ.*.[12] | refute.*.1 | odd.*.[02]) ;;
  equal.*.2 | refute.*.2) grep -q TIMEOUT "$W/$c/log" || { bad=1; cat "$W/$c/log"; } ;; # a slow machine is no failure
  *) bad=1; cat "$W/$c/log" ;;
  esac
done
if "$check_helpers"; then
  output_rc=0
  [ "$mode" != split ] || output_rc=5
  for c in input_width.5 output_width.$output_rc power_on.2 clock_domains.2; do
    rc=$(cat "$W/${c%.*}/rc")
    echo "${c%.*} rc=$rc"
    [ "$rc" = "${c#*.}" ] || { bad=1; cat "$W/${c%.*}/log"; }
  done
fi
[ "$bad" -eq 0 ] || fail "wrong verdicts (see above)"
echo "PASS"
