#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

set -u

LHD=lhd/lhd
SRC=inou/slang/tests/sv/scalar_initial_no_reset.v
TOP=scalar_initial_no_reset
W="${TEST_TMPDIR:-/tmp/scalar_initial_no_reset_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  [ -f "$W/prp/$TOP.prp" ] && sed -n '1,80p' "$W/prp/$TOP.prp" >&2
  [ -f "$W/diag.jsonl" ] && sed -n '1,80p' "$W/diag.jsonl" >&2
  exit 1
}

"$LHD" compile "$SRC" --reader slang --top "$TOP" \
  --emit-dir pyrope:"$W/prp" --emit verilog:"$W/out.v" \
  --emit diagnostics:"$W/diag.jsonl" --workdir "$W/work" -q >/dev/null 2>&1 \
  || fail "compile failed"

PRP="$W/prp/$TOP.prp"
[ -s "$PRP" ] || fail "Pyrope unit was not emitted"
[ -s "$W/out.v" ] || fail "Verilog was not emitted"
[ -f "$W/diag.jsonl" ] || fail "diagnostics were not emitted"

# Slang seeds a packed temporary before assigning its individual slices.
# It needs a destination-wide fill, even if the importer used a single X.
cat >"$W/wild.sv" <<'SV'
module wild(input logic [7:0] x, input logic sel, output logic [15:0] y);
  logic [7:0] tmp [2];
  always_comb begin
    tmp[0] = x;
    tmp[1] = ~x;
    y = {tmp[sel],tmp[~sel]};
  end
endmodule
SV
"$LHD" compile verilog --top wild --emit-dir "pyrope:$W/wild" --workdir "$W/wildwork" -q -- "$W/wild.sv" \
  || fail "packed temporary did not round trip"
grep -q 'mut tmp:U16 = 0b?$' "$W/wild/wild.prp" || fail "partial writes lost their typed fill"

# A signed packed local also needs its width before the first lane write.
# The final lane controls the sign of the widened 80-bit result.
cat >"$W/wide_seed.sv" <<'SV'
module wide_seed(input logic [17:0] d, input logic en, output logic signed [79:0] y,
                 output logic signed [88:0] undriven, output logic signed [79:0] partial);
  logic signed [3:0][17:0] lane;
  logic signed [79:0] tmp;
  always_comb begin
    for (int i=0;i<4;i++) lane[i] = i == 3 && en ? ~d : d;
    y = lane;
    if (en) tmp = y;
    partial = tmp;
  end
endmodule
SV
"$LHD" compile verilog --top wide_seed --emit-dir "pyrope:$W/signed" --emit "verilog:$W/signed.v" --workdir "$W/signedwork" -q -- "$W/wide_seed.sv" \
  || fail "signed packed temporary did not compile"
grep -q 'mut lane:S72 ' "$W/signed/wide_seed.prp" || fail "signed lane seed lost its declared width"
grep -Eq '^ +((mut )?lane:S72|lane) = 0b\?$' "$W/signed/wide_seed.prp" || fail "signed lane seed lost its fill"
# A single signed unknown bit widened to the port width would correlate
# every output bit. Check the independent digits before the round trip.
for width in 80 89; do
  grep -Eq "${width}'sb[?]{${width}};" "$W/signed.v" || fail "signed $width-bit fill collapsed to a single sign bit"
done
"$LHD" lec --ref "verilog:$W/wide_seed.sv" --impl "pyrope:$W/signed/wide_seed.prp" --top wide_seed \
  --set formal.effort=proof --workdir "$W/signedlec" --result-json "$W/signed.json" || fail "signed packed round trip failed"
grep -q '"verdict":"proven-full"' "$W/signed.json" || fail "signed packed round trip was not proved"

# The default is inlined from an SSA temporary for y, and sized by a
# get_mask for z. The partial literal in h retains four known high zeros.
cat >"$W/arm.sv" <<'SV'
module arm(input logic [7:0] d, input logic en, output logic [7:0] y, z, h);
  logic [7:0] tmp;
  always_comb begin
    tmp = 'x;
    if (en) tmp = d;
    y = tmp;
    z = en ? d : 'x;
    h = en ? d : 8'b0000xxxx;
  end
endmodule
SV
"$LHD" compile verilog --top arm --emit-dir "pyrope:$W/arm" --workdir "$W/armwork" -q -- "$W/arm.sv" \
  || fail "sized mux arms did not compile"
[ "$(grep -Fc 'else { 0b? }' "$W/arm/arm.prp")" -eq 2 ] || fail "full-width mux arms were not compacted"
grep -Fq 'else { 0ub????#[0..<8] }' "$W/arm/arm.prp" || fail "partial mux arm lost known high bits"
"$LHD" lec --ref "verilog:$W/arm.sv" --impl "pyrope:$W/arm/arm.prp" --top arm --set formal.effort=proof \
  --workdir "$W/armlec" --result-json "$W/arm.json" || fail "mux arm round trip failed"
grep -q '"verdict":"proven-full"' "$W/arm.json" || fail "mux arm round trip was not proved"

# A selected lane has its own width. Slang sizes each RHS with a get_mask.
# The second slice has eight known upper zeros that must stay known.
cat >"$W/lane.sv" <<'SV'
module lane(input logic [31:0] d, input logic en, output logic [31:0] q);
  logic [31:0] t;
  always_comb begin
    t = d;
    if (en) begin
      t[14:3] = 12'bxxxxxxxxxxxx;
      t[27:16] = 12'b00000000xxxx;
    end
    q = t;
  end
endmodule
SV
"$LHD" compile verilog --top lane --emit-dir "pyrope:$W/lane" --workdir "$W/lanework" -q -- "$W/lane.sv" \
  || fail "selected writes did not compile"
grep -Fq 't#[3..<15] = 0b?' "$W/lane/lane.prp" || fail "full lane fill was not compacted"
grep -Fq 't#[16..<28] = 0ub????#[0..<12]' "$W/lane/lane.prp" || fail "short lane fill lost its high zeros"
"$LHD" lec --ref "verilog:$W/lane.sv" --impl "pyrope:$W/lane/lane.prp" --top lane --set formal.effort=proof \
  --workdir "$W/lanelec" --result-json "$W/lane.json" || fail "selected writes failed LEC"
grep -q '"verdict":"proven-full"' "$W/lane.json" || fail "selected writes were not proved"

# A declaration initializer and an initial-block assignment are power-on
# contents, with no invented reset. Both the Pyrope round trip and Verilog
# output must retain that distinction from reset_q below.
grep -Eq 'reg decl_q:U8:\[initial=(165|0xa5), reset_pin=false, ordering="old"\]' "$PRP" \
  || fail "declaration initializer did not remain resetless power-on contents"
grep -Eq 'reg block_q:U8:\[initial=60, reset_pin=false, ordering="old"\]' "$PRP" \
  || fail "initial-block assignment did not remain resetless power-on contents"
grep -Eq 'initial decl_q = .*a5' "$W/out.v" \
  || fail "declaration-initialized register lost its power-on value"
grep -Eq 'initial block_q = .*3c' "$W/out.v" \
  || fail "initial-block register lost its power-on value"

# An explicit source reset is preserved as the register's one initial value, and
# such a register must not receive the no-reset warning.
grep -q 'reg reset_q:U8:\[initial=17, reset_pin=rst, async=true, ordering="old"\]' "$PRP" \
  || fail "explicit reset value was not preserved"
grep -Eq 'reset_q <= .*11' "$W/out.v" \
  || fail "explicit reset assignment was replaced by the declaration initializer"
grep -q 'initial-without-reset.*reset_q' "$W/diag.jsonl" \
  && fail "explicitly reset register received the no-reset warning"

grep -q 'initial-without-reset' "$W/diag.jsonl" \
  && fail "a supported power-on initializer was reported as lossy"

# An independent oracle must actually compare the generated RTL and a Pyrope
# recompile against the original, including their power-on states.
CHECK="$(pwd)/inou/yosys/lgcheck"
YOSYS="$(pwd)/inou/yosys/yosys2"
SOURCE="$(pwd)/$SRC"
"$LHD" compile "$PRP" --top "$TOP" --emit verilog:"$W/roundtrip.v" \
  --workdir "$W/roundtrip-work" -q >"$W/roundtrip.log" 2>&1 \
  || fail "emitted Pyrope did not recompile"
for rtl in out roundtrip; do
  (cd "$W" && LGCHECK_EQUIV_TIMEOUT=5 "$CHECK" --implementation "$W/$rtl.v" \
    --reference "$SOURCE" --top "$TOP" --yosys "$YOSYS") >"$W/$rtl-oracle.log" 2>&1 \
    || { cat "$W/$rtl-oracle.log" >&2; fail "$rtl RTL differs from the original power-on behavior"; }
done

# A register has ONE initial value: its power-on value IS its reset value (they
# ride the same `initial` pin, the rule upass.tolg already enforces for a reg
# ARRAY). A declaration initializer that DISAGREES with an explicit reset value
# cannot be represented, and neither silent outcome was acceptable -- the async
# spelling dropped the power-on value while the synchronous one reset to it
# instead of to the source's reset value. Refuse the contradiction.
cat >"$W/reset_init_mismatch.v" <<'SV'
module reset_init_mismatch(input clk, rst, input [7:0] d, output reg [7:0] q);
  reg [7:0] r = 8'hA5;                   // power-on 0xA5 ...
  always @(posedge clk or posedge rst) begin
    if (rst) r <= 8'h00;                 // ... but reset to 0x00
    else r <= d;
  end
  always @(posedge clk) q <= r;
endmodule
SV
"$LHD" compile "$W/reset_init_mismatch.v" --reader slang --top reset_init_mismatch \
  --workdir "$W/mismatch-work" >"$W/mismatch.log" 2>&1 \
  && fail "a declaration initializer that disagrees with the reset value was accepted"
grep -q '"code":"reset-init-mismatch"' "$W/mismatch.log" \
  || { sed -n '1,40p' "$W/mismatch.log" >&2; fail "the contradiction was not reported as reset-init-mismatch"; }
grep -q '"severity":"error"' "$W/mismatch.log" \
  || fail "the reset/init contradiction was not an error"
grep -q 'initial-without-reset' "$W/mismatch.log" \
  && fail "a register with an explicit reset also got the no-reset warning"

# The SAME value in both places is one register spelled twice, not a clash.
cat >"$W/reset_init_agree.v" <<'SV'
module reset_init_agree(input clk, rst, input [7:0] d, output reg [7:0] q);
  reg [7:0] r = 8'hA5;
  always @(posedge clk or posedge rst) begin
    if (rst) r <= 8'hA5;
    else r <= d;
  end
  always @(posedge clk) q <= r;
endmodule
SV
"$LHD" compile "$W/reset_init_agree.v" --reader slang --top reset_init_agree \
  --workdir "$W/agree-work" >"$W/agree.log" 2>&1 \
  || { sed -n '1,40p' "$W/agree.log" >&2; fail "a declaration initializer equal to the reset value was refused"; }
grep -q 'reset-init-mismatch' "$W/agree.log" \
  && fail "matching power-on and reset values were reported as a contradiction"
# ... but an initializer next to a reset still says two things about power-on: warn once per register.
grep -q '"severity":"warning".*"code":"reg-init-and-reset".*register .r.' "$W/agree.log" \
  || { sed -n '1,40p' "$W/agree.log" >&2; fail "an initializer together with a reset did not warn (reg-init-and-reset)"; }
[ "$(grep -c '"code":"reg-init-and-reset"' "$W/agree.log")" = 1 ] \
  || fail "reg-init-and-reset was not reported exactly once for the register"

# ── synchronous reset recognition ────────────────────────────────────────────
# `always_ff @(posedge clk) if (rst) q <= C; else q <= d;` is a RESET, not
# ordinary clocked logic. It carries no extra edge trigger, so it used to lower
# as a data-path mux: the register had no reset in LiveHD's vocabulary at all,
# which is what let the contradiction above go undiagnosed on this spelling.
cat >"$W/sync_reset.v" <<'SV'
module sync_reset(input clk, rst, rst_n, enable, input [7:0] d, e,
                  output reg [7:0] q, p, lo, en_q, dyn);
  always @(posedge clk) begin                 // recognized: two regs, one arm
    if (rst) begin q <= 8'h00; p <= 8'h3C; end
    else     begin q <= d;     p <= q;     end
  end
  always @(posedge clk) begin                 // recognized: active low
    if (!rst_n) lo <= 8'h2A;
    else        lo <= d;
  end
  always @(posedge clk) begin                 // NOT a reset: not a reset name
    if (enable) en_q <= 8'h00;
    else        en_q <= d;
  end
  always @(posedge clk) begin                 // NOT a reset: runtime value
    if (rst) dyn <= e;
    else     dyn <= d;
  end
endmodule
SV
"$LHD" compile "$W/sync_reset.v" --reader slang --top sync_reset \
  --emit-dir pyrope:"$W/sync_prp" --workdir "$W/sync-work" -q >/dev/null 2>&1 \
  || fail "the synchronous-reset fixture did not compile"
SP="$W/sync_prp/sync_reset.prp"
grep -q 'reg q:U8:\[initial=0, reset_pin=rst, async=false, ordering="old"\]' "$SP" \
  || fail "a synchronous `if (rst)` guard was not recognized as a reset"
grep -q 'reg p:U8:\[initial=60, reset_pin=rst, async=false\]' "$SP" \
  || fail "the second register of the same reset arm was not recognized"
grep -q 'reg lo:U8:\[initial=42, reset_pin=rst_n, async=false, negreset=true\]' "$SP" \
  || fail "an active-low synchronous reset lost its polarity"
# The guard must stay narrow: a reset is recognized by the SHARED reset-name
# token test, and its value must be constant. Anything else is ordinary logic,
# and reclassifying it would put a functional enable on the design's reset pin.
grep -q 'reg en_q:U8:\[reset_pin=false\] = 0b?$' "$SP" \
  || fail "an enable-guarded register was reclassified as reset-bearing: $(grep 'reg en_q' "$SP")"
grep -q 'reg dyn:U8:\[reset_pin=false\] = 0b?$' "$SP" \
  || fail "a runtime `if (rst) q <= e` value was treated as a reset value: $(grep 'reg dyn' "$SP")"

# The Migen/LiteX spelling: one process, ordinary body, and an else-less reset
# conditional (last, or followed only by writes to other registers). Last write wins, so it is a synchronous
# reset of the registers it assigns that no later statement writes; the body is
# kept as written.
cat >"$W/trailing_reset.v" <<'SV'
module trailing_reset(input clk, sys_reset, en, input [7:0] d,
                      output [7:0] q, p, m, w, o, u, v);
  reg int_rst = 1'd1;
  wire sys_rst;
  assign sys_rst = int_rst;
  always @(posedge clk) int_rst <= sys_reset;
  reg [7:0] r = 8'd0;                          // recognized: initializer agrees
  reg [7:0] s;                                 // recognized: no initializer
  reg [7:0] mm = 8'd5;                         // declined: initializer disagrees
  always @(posedge clk) begin
    if (en) r <= d;
    s <= r + d;
    if (sys_rst) begin r <= 8'd0; s <= 8'h3C; end
  end
  always @(posedge clk) begin
    mm <= d;
    if (sys_rst) mm <= 8'd0;
  end
  reg [7:0] ww;                                // NOT a reset: not the last statement
  always @(posedge clk) begin
    if (sys_rst) ww <= 8'd0;
    ww <= d;
  end
  reg [7:0] oo;                                // NOT a reset: not a reset name
  always @(posedge clk) begin
    oo <= d;
    if (en) oo <= 8'd0;
  end
  reg [7:0] uu, vv;                            // uu recognized: only an unrelated write follows
  always @(posedge clk) begin
    if (en) uu <= d;
    if (sys_rst) uu <= 8'd7;
    vv <= uu;                                  // vv: unreset, written after the reset arm
  end
  assign q = r; assign p = s; assign m = mm; assign w = ww; assign o = oo; assign u = uu; assign v = vv;
endmodule
SV
"$LHD" compile "$W/trailing_reset.v" --reader slang --top trailing_reset \
  --emit-dir pyrope:"$W/trail_prp" --emit verilog:"$W/trail.v" --workdir "$W/trail-work" >"$W/trail.log" 2>&1 \
  || { sed -n '1,40p' "$W/trail.log" >&2; fail "the trailing-reset fixture did not compile"; }
TP="$W/trail_prp/trailing_reset.prp"
grep -Eq 'reg r:U8:\[initial=0, reset_pin=sys_rst[_a-z0-9]*, async=false, ordering="old"\]' "$TP" \
  || fail "a trailing else-less reset conditional was not recognized: $(grep 'reg r:' "$TP")"
grep -Eq 'reg s:U8:\[initial=60, reset_pin=sys_rst[_a-z0-9]*, async=false, ordering="old"\]' "$TP" \
  || fail "the second register of the trailing reset arm was not recognized: $(grep 'reg s:' "$TP")"
grep -Eq 'reg uu:U8:\[initial=7, reset_pin=sys_rst[_a-z0-9]*, async=false, ordering="old"\]' "$TP" \
  || fail "a reset conditional followed only by unrelated writes was not recognized: $(grep 'reg uu:' "$TP")"
grep -q 'reset_pin=sys_rst' <(grep 'reg vv:' "$TP") \
  && fail "a register written after the reset arm got the reset"
grep -q 'reset_pin=sys_rst' <(grep 'reg mm:' "$TP") \
  && fail "a trailing reset whose value contradicts the initializer was recognized"
grep -q 'reset-init-mismatch' "$W/trail.log" \
  && fail "the else-less trailing form turned an initializer clash into an error"
grep -q 'reset_pin=sys_rst' <(grep 'reg ww:' "$TP") \
  && fail "a reset conditional followed by another write was recognized as a reset"
grep -q 'reset_pin=en' <(grep 'reg oo:' "$TP") \
  && fail "an enable-guarded trailing conditional was recognized as a reset"
"$LHD" lec --impl verilog:"$W/trail.v" --ref verilog:"$W/trailing_reset.v" --top trailing_reset \
  --workdir "$W/trail-lec" >"$W/trail-lec.log" 2>&1 \
  || { tail -5 "$W/trail-lec.log" >&2; fail "the trailing-reset netlist is not equivalent to its source"; }

echo "PASS: scalar power-on values preserve resetless behavior through both outputs"
