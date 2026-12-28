#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# One variable, several kinds of driver. The entries of an array (or the bits of
# a vector) can each have their own: `assign s[0] = d;` next to
# `always_ff @(posedge clk) s[i] <= s[i-1];`, two clocks, a clock and a latch.
# The reader used to make the whole variable one register, so the combinational
# entry arrived a cycle late, without a warning.
#
#   1. each design is equivalent to the same one with a variable per entry, which
#      has a single kind of driver (a bounded proof: one register holds what the
#      reference keeps in three, and every design settles in a few cycles)
#   2. a reference with the old reading (entry 0 a register too) is refuted
#   3. what cannot be built is refused: a reset of only some of the bits that a
#      process holds, a latch that loads what it holds, an array past the size
#      limit, a reset that waits for another one
#
# The pairs at the end cover the neighbors of these shapes: `=` in clocked
# processes, latches that read themselves, arrays of structs, concatenated
# targets, interfaces, and word-level loops that are no loops bit by bit.

set -u
LHD=${LHD:-lhd/lhd}
W="${TEST_TMPDIR:-$(mktemp -d)}"
mkdir -p "$W"
fail=0
say() { if [ "$1" = 0 ]; then echo "ok: $2"; else echo "FAIL: $2"; fail=1; fi; }

PORTS='input clk, input ck2, input rst, input rst2, input en, input [3:0] we, input [7:0] d, input [7:0] e, input [1:0] a'
NAMES=()
# design NAME MIXED SPLIT [DECL]: the statements over `s` and over s0..s3.
design() {
  local n=$1 u='output [7:0] q, output [31:0] v' decl=${4:-'logic [7:0] s [4];'}
  NAMES+=("$n")
  cat >"$W/$n.sv" <<SV
module $n($PORTS, $u);
  $decl
  $2
  assign v = {s[3], s[2], s[1], s[0]};
  assign q = s[a];
endmodule
SV
  cat >"$W/${n}_ref.sv" <<SV
module $n($PORTS, $u);
  logic [7:0] s0, s1, s2, s3;
  $3
  assign v = {s3, s2, s1, s0};
  assign q = v[8 * a +: 8];
endmodule
SV
}
CK='always_ff @(posedge clk)'
SHIFT="$CK begin s1 <= s0; s2 <= s1; s3 <= s2; end"
GEN="for (genvar i = 1; i < 4; i++) $CK s[i] <= s[i-1];"
LOOP="$CK for (int i = 1; i < 4; i++) s[i] <= s[i-1];"
PACKED='logic [3:0][7:0] s;'
design pipe          "assign s[0] = d; $GEN"                                "assign s0 = d; $SHIFT"
design pipe_late     "assign s[0] = d; $GEN"                                "$CK s0 <= d; $SHIFT"
design comb          "always_comb begin s[0] = d; if (en) s[0] = e; end $LOOP" "assign s0 = en ? e : d; $SHIFT"
design up            "assign s[0] = d; $LOOP"                               "assign s0 = d; $SHIFT" 'logic [7:0] s [0:3];'
design packed_pipe   "assign s[0] = d; $GEN"                                "assign s0 = d; $SHIFT" "$PACKED"
design packed_comb   "always_comb s[0] = d ^ e; $LOOP"                      "assign s0 = d ^ e; $SHIFT" "$PACKED"
design bits          "assign s[0][3:0] = d[3:0]; $CK begin s[0][7:4] <= s[0][3:0]; s[1] <= s[0]; s[2] <= s[1]; s[3] <= s[2]; end" \
                     "assign s0[3:0] = d[3:0]; logic [3:0] h; $CK h <= d[3:0]; assign s0[7:4] = h; $SHIFT"
design instance_out  "add1 u(d, s[0]); $GEN"                                "assign s0 = d + 8'd1; $SHIFT"
echo 'module add1(input [7:0] x, output [7:0] y); assign y = x + 8'"'"'d1; endmodule' >>"$W/instance_out.sv"
design enabled       "assign s[0] = d; always_ff @(posedge clk) if (en) for (int i = 1; i < 4; i++) s[i] <= s[i-1];" \
                     "assign s0 = d; always_ff @(posedge clk) if (en) begin s1 <= s0; s2 <= s1; s3 <= s2; end"
design written       "assign s[0] = 0; $CK if (en && a != 0) s[a] <= d;"    \
                     "assign s0 = 0; $CK if (en) begin if (a == 1) s1 <= d; if (a == 2) s2 <= d; if (a == 3) s3 <= d; end"
design zero_reset    "assign s[0] = 0; always_ff @(posedge clk or negedge rst2) if (!rst2) for (int i = 1; i < 4; i++) s[i] <= 7; else if (en && a != 0) s[a] <= d;" \
                     "assign s0 = 0; always_ff @(posedge clk or negedge rst2) if (!rst2) begin s1 <= 7; s2 <= 7; s3 <= 7; end else if (en) begin if (a == 1) s1 <= d; if (a == 2) s2 <= d; if (a == 3) s3 <= d; end"
design blocking      "assign s[0] = d; $CK begin s[1] = s[0]; s[2] = s[1] ^ e; s[3] = s[2]; end" \
                     "assign s0 = d; $CK begin s1 <= s0; s2 <= s0 ^ e; s3 <= s0 ^ e; end"
design contents      "assign s[0] = d; initial begin s[1] = 1; s[2] = 2; s[3] = 3; end $LOOP" \
                     "assign s0 = d; initial begin s1 = 1; s2 = 2; s3 = 3; end $SHIFT"
design two_clocks    "assign s[0] = d; $CK s[1] <= s[0]; always_ff @(posedge ck2) begin s[2] <= s[1]; s[3] <= s[2]; end" \
                     "assign s0 = d; $CK s1 <= s0; always_ff @(posedge ck2) begin s2 <= s1; s3 <= s2; end"
design packed_clocks "always_ff @(posedge ck2) s[0] <= d; $GEN"             "always_ff @(posedge ck2) s0 <= d; $SHIFT" "$PACKED"
design two_edges     "assign s[0] = d; always_ff @(negedge clk) s[1] <= s[0]; $CK begin s[2] <= s[1]; s[3] <= s[2]; end" \
                     "assign s0 = d; always_ff @(negedge clk) s1 <= s0; $CK begin s2 <= s1; s3 <= s2; end"
RUN='else begin s[1] <= s[0]; s[2] <= s[1]; s[3] <= s[2]; end'
RUNS='else begin s1 <= s0; s2 <= s1; s3 <= s2; end'
AR='always_ff @(posedge clk or posedge rst) if (rst)'
design async_reset   "assign s[0] = d; $AR for (int i = 1; i < 4; i++) s[i] <= 8'(i); $RUN" "assign s0 = d; $AR begin s1 <= 1; s2 <= 2; s3 <= 3; end $RUNS"
design two_resets    "assign s[0] = d; $AR s[1] <= 5; else s[1] <= s[0]; always_ff @(posedge clk or negedge rst2) if (!rst2) s[2] <= 6; else s[2] <= s[1]; $CK s[3] <= s[2];" \
                     "assign s0 = d; $AR s1 <= 5; else s1 <= s0; always_ff @(posedge clk or negedge rst2) if (!rst2) s2 <= 6; else s2 <= s1; $CK s3 <= s2;"
design packed_reset  "$AR s[0] <= 5; else s[0] <= d; $GEN"                  "$AR s0 <= 5; else s0 <= d; $SHIFT" "$PACKED"
design sync_reset    "assign s[0] = d; $CK if (rst) begin s[1] <= 1; s[2] <= 2; end $RUN" "assign s0 = d; $CK if (rst) begin s1 <= 1; s2 <= 2; end $RUNS"
design reversed      "always_comb begin s[1] = s[0] + e; s[2] = s[1] ^ s[3]; end always_comb begin s[0] = d; s[3] = s[0] + 1; end" \
                     "assign s0 = d; assign s3 = s0 + 8'd1; assign s1 = s0 + e; assign s2 = s1 ^ s3;"
design latches       "for (genvar i = 0; i < 4; i++) always_latch if (we[i]) s[i] = d;" \
                     "always_latch if (we[0]) s0 = d; always_latch if (we[1]) s1 = d; always_latch if (we[2]) s2 = d; always_latch if (we[3]) s3 = d;"
design latch_first   "always_latch if (en) s[0] = d; $GEN"                  "always_latch if (en) s0 = d; $SHIFT"

ports_2d='input clk, input [7:0] d, input [7:0] e, input i, input [1:0] j, output [47:0] v, output [7:0] q'
NAMES+=(rows fields copies turned)
cat >"$W/rows.sv" <<SV
module rows($ports_2d);
  logic [7:0] s [2][3];
  assign s[0] = '{d, e, d ^ e};
  $CK s[1] <= s[0];
  assign v = {s[1][2], s[1][1], s[1][0], s[0][2], s[0][1], s[0][0]};
  assign q = s[i][j];
endmodule
SV
cat >"$W/rows_ref.sv" <<SV
module rows($ports_2d);
  logic [7:0] r0, r1, r2;
  $CK begin r0 <= d; r1 <= e; r2 <= d ^ e; end
  assign v = {r2, r1, r0, d ^ e, e, d};
  assign q = i ? (j == 0 ? r0 : j == 1 ? r1 : j == 2 ? r2 : 8'hx) : (j == 0 ? d : j == 1 ? e : j == 2 ? d ^ e : 8'hx);
endmodule
SV
cat >"$W/fields.sv" <<SV
module fields($ports_2d);
  typedef struct packed {logic valid; logic [6:0] data;} item;
  item s [3];
  assign s[0] = '{valid: d[0], data: e[6:0]};
  $CK for (int k = 1; k < 3; k++) begin s[k].valid <= s[k-1].valid; if (s[k-1].valid) s[k].data <= s[k-1].data; end
  assign v = {24'd0, s[2], s[1], s[0]};
  assign q = s[1].data;
endmodule
SV
cat >"$W/fields_ref.sv" <<SV
module fields($ports_2d);
  logic v1, v2;
  logic [6:0] d1, d2;
  $CK begin v1 <= d[0]; v2 <= v1; if (d[0]) d1 <= e[6:0]; if (v1) d2 <= d1; end
  assign v = {24'd0, v2, d2, v1, d1, d[0], e[6:0]};
  assign q = {1'b0, d1};
endmodule
SV

cat >"$W/copies.sv" <<SV
module copies($ports_2d);
  typedef struct packed {logic valid; logic [6:0] data;} item;
  item s [0:2];
  item m [2:0];
  assign s[0] = d;
  $CK begin s[1] <= s[0]; s[2] <= m[2]; if (i) m <= s; else m[0] <= e; end
  assign v = {m[2], m[1], m[0], s[2], s[1], s[0]};
  assign q = 0;
endmodule
SV
cat >"$W/copies_ref.sv" <<SV
module copies($ports_2d);
  logic [7:0] s1, s2, m0, m1, m2;
  // the leftmost entries correspond: s[0] and m[2]
  $CK begin s1 <= d; s2 <= m2; if (i) begin m2 <= d; m1 <= s1; m0 <= s2; end else m0 <= e; end
  assign v = {m2, m1, m0, s2, s1, d};
  assign q = 0;
endmodule
SV

# Two registered arrays of structs whose ranges run in opposite directions.
cat >"$W/turned.sv" <<SV
module turned($ports_2d);
  typedef struct packed {logic valid; logic [6:0] data;} item;
  item m [1:0][0:1];
  item n [2][1:0];
  $CK begin m[i][j[0]] <= d; n <= m; end
  assign v = {16'd0, n[1][1], n[1][0], n[0][1], n[0][0]};
  assign q = n[i][j[0]];
endmodule
SV
cat >"$W/turned_ref.sv" <<SV
module turned($ports_2d);
  logic [7:0] m00, m01, m10, m11, n00, n01, n10, n11;
  $CK begin
    if (!i && !j[0]) m00 <= d; if (!i && j[0]) m01 <= d; if (i && !j[0]) m10 <= d; if (i && j[0]) m11 <= d;
    n01 <= m10; n00 <= m11; n11 <= m00; n10 <= m01;
  end
  assign v = {16'd0, n11, n10, n01, n00};
  assign q = i ? (j[0] ? n11 : n10) : (j[0] ? n01 : n00);
endmodule
SV

# A design and a reference with their own ports: the shapes that decide who drives which bits, and what a process sees.
pair() {  # NAME PORTS BODY REFERENCE_BODY
  NAMES+=("$1")
  printf 'module %s(%s);\n%s\nendmodule\n' "$1" "$2" "$3" >"$W/$1.sv"
  printf 'module %s(%s);\n%s\nendmodule\n' "$1" "$2" "$4" >"$W/${1}_ref.sv"
}
IO='input clk, input ck2, input rst, input en, input c, input [7:0] d, input [7:0] e, input [1:0] a, output logic [31:0] v'
S4='logic [7:0] s [4];'
HALVES='typedef struct packed {logic [3:0] x; logic [3:0] y;} rec;'
R4='logic [7:0] s0, s1, s2, s3; assign v = {s3, s2, s1, s0};'
O4='assign v = {s[3], s[2], s[1], s[0]};'
# Only the lowering knows the positions a loop variable gives.
pair loop_index 'input [63:0] kk, input [1:0][7:0] first, input op, output logic [7:0][7:0] o' \
  'logic [7:0][7:0] r; wire [7:0][7:0] k = kk; assign o = r;
   for (genvar g = 0; g < 2; g++) always_comb begin r[g*4] = first[g]; for (int i = 1; i < 4; i++) r[g*4+i] = op ? r[g*4+i-1] ^ k[g*4+i] : k[g*4+i]; end' \
  'wire [7:0][7:0] k = kk; assign o[0] = first[0]; assign o[4] = first[1];
   assign o[1] = op ? o[0] ^ k[1] : k[1]; assign o[2] = op ? o[1] ^ k[2] : k[2]; assign o[3] = op ? o[2] ^ k[3] : k[3];
   assign o[5] = op ? o[4] ^ k[5] : k[5]; assign o[6] = op ? o[5] ^ k[6] : k[6]; assign o[7] = op ? o[6] ^ k[7] : k[7];'
# Each process reads what the one after it writes.
pair loop_chain 'input [31:0] kk, input [7:0] first, output logic [3:0][7:0] o' \
  'logic [3:0][7:0] r; wire [3:0][7:0] k = kk; assign o = r;
   for (genvar g = 1; g >= 0; g--) always_comb begin r[g*2] = g == 0 ? first : r[g*2-1] ^ k[g*2]; for (int i = 1; i < 2; i++) r[g*2+i] = r[g*2+i-1] + k[g*2+i]; end' \
  'wire [3:0][7:0] k = kk; logic [7:0] r0, r1, r2, r3; assign o = {r3, r2, r1, r0};
   assign r0 = first; assign r1 = r0 + k[1]; assign r2 = r1 ^ k[2]; assign r3 = r2 + k[3];'
pair moving_comb "$IO" "$S4 $O4 assign s[0] = d; always @* begin for (int i = 1; i < 4; i++) s[i] = e; if (a != 0) s[a] = d; end" \
  "$R4 assign s0 = d; assign s1 = a == 1 ? d : e; assign s2 = a == 2 ? d : e; assign s3 = a == 3 ? d : e;"
pair targets "$IO" "$S4 $O4 always_comb {s[0], s[1]} = {d, e}; $CK {s[2], s[3]} <= {s[1], s[0]};" \
  "$R4 assign s0 = d; assign s1 = e; $CK begin s2 <= s1; s3 <= s0; end"
pair in_function "$IO" "$S4 $O4 function [7:0] older(input [1:0] i); older = s[i] ^ e; endfunction
   assign s[0] = d; $CK begin s[1] <= older(0); s[2] <= older(1); s[3] <= older(2); end" \
  "$R4 assign s0 = d; $CK begin s1 <= s0 ^ e; s2 <= s1 ^ e; s3 <= s2 ^ e; end"
pair gate "$IO" "logic [3:0] s; assign v = s; and g(s[0], d[0], e[0]); buf b(s[1], s[2]); $CK begin s[2] <= s[0]; s[3] <= s[1]; end" \
  "logic s2, s3; assign v = {s3, s2, s2, d[0] & e[0]}; $CK begin s2 <= d[0] & e[0]; s3 <= s2; end"
pair dead_arm "$IO" "localparam P = 0; $S4 $O4 assign s[0] = d; $CK begin if (P) s[0] <= e; s[1] <= s[0]; s[2] <= s[1]; s[3] <= s[2]; end" \
  "$R4 assign s0 = d; $SHIFT"
pair reset_only "$IO" "logic [7:0] s; assign v = s; $AR s <= 8'h80; else s[6:0] <= d[6:0];" \
  "logic [6:0] l; logic h; assign v = {h, l}; $AR l <= 0; else l <= d[6:0]; $AR h <= 1; else h <= h;"
pair signed_latch "$IO" "logic signed [7:0] s [2]; assign v = {s[1], s[0]}; always_latch if (en) s[0] = d; $CK s[1] <= s[0] >>> 1;" \
  "logic signed [7:0] s0, s1; assign v = {s1, s0}; always_latch if (en) s0 = d; $CK s1 <= s0 >>> 1;"
pair constant_latch "$IO" "logic l; assign v = l; always_latch if (en) l = 1;" "logic l; assign v = l; always_latch if (en) l = en;"
pair latch_entries "$IO" "$S4 $O4 always_latch if (en) for (int i = 0; i < 4; i++) if (c) s[i] = d + 8'(i); else s[i] = e;" \
  "$R4 always_latch if (en) begin s0 = c ? d : e; s1 = c ? d + 8'd1 : e; s2 = c ? d + 8'd2 : e; s3 = c ? d + 8'd3 : e; end"
pair scratch "$IO" "logic [7:0] t, x, y; assign v = {x, y}; $CK begin t = d + 1; x <= t; end always @(posedge ck2) begin t = e ^ 3; y <= t ^ d; end" \
  "logic [7:0] x, y; assign v = {x, y}; $CK x <= d + 8'd1; always @(posedge ck2) y <= e ^ 8'd3 ^ d;"
pair file_reset "$IO" "logic [3:0][7:0] s; assign v = s; $AR s[0] <= 5; else s[0] <= e; $CK if (en) s[{1'b1, a[0]}] <= d; else s[1] <= d;" \
  "$R4 $AR s0 <= 5; else s0 <= e; $CK if (!en) s1 <= d; else if (a[0]) s3 <= d; else s2 <= d;"
pair two_ports "$IO" "logic [3:0][7:0] s; assign v = s[a]; $CK if (en) s[a] <= d; always_ff @(posedge ck2) if (c) s[e[1:0]] <= e;" \
  "logic [7:0] s [4]; assign v = s[a]; $CK if (en) s[a] <= d; always_ff @(posedge ck2) if (c) s[e[1:0]] <= e;"
# With '=', a write under a condition stays when a later one writes other bits, and a later overlapping one wins.
pair current_bits "$IO" "logic [3:0] s; assign v = s; always @(posedge clk) begin if (c) s[0] = d[0]; s[1] = d[1]; end" \
  "logic s0, s1; logic [1:0] h; assign v = {h, s1, s0}; $CK begin if (c) s0 <= d[0]; s1 <= d[1]; h <= h; end"
pair current_overlap "$IO" "logic [7:0] s; assign v = s; always @(posedge clk) begin if (c) s[5:0] = d[5:0]; else s[7:6] = d[7:6]; s[3:2] = e[3:2] ^ s[1:0]; end" \
  "logic [1:0] w, x, y, z; assign v = {z, y, x, w};
   $CK begin if (c) begin w <= d[1:0]; y <= d[5:4]; end else z <= d[7:6]; x <= e[3:2] ^ (c ? d[1:0] : w); end"
# foreach visits the entries from the left bound to the right one: here the lowest set bit is the last match.
pair visit_order "$IO" 'always_comb begin v = 0; foreach (d[i]) if (d[i]) v = i; end' \
  'always_comb casez (d) 8'"'b???????1"': v = 0; 8'"'b??????10"': v = 1; 8'"'b?????100"': v = 2; 8'"'b????1000"': v = 3; 8'"'b???10000"': v = 4;
     8'"'b??100000"': v = 5; 8'"'b?1000000"': v = 6; 8'"'b10000000"': v = 7; default: v = 0; endcase'
pair signed_fields "$IO" "typedef struct packed {logic signed [2:0] x; logic [2:0] y; logic signed [1:0] z;} item; item s [4]; assign v = s[a]; $CK if (en) begin s[e[1:0]] <= d; if (c) s[e[1:0]].y <= e[7:5]; end" \
  "logic [7:0] s [4]; assign v = s[a]; $CK if (en) s[e[1:0]] <= c ? {d[7:5], e[7:5], d[1:0]} : d;"
pair any_entry "$IO" "$S4 assign v = e inside {s}; $CK if (en) s[a] <= d;" \
  "logic [7:0] s0, s1, s2, s3; assign v = e == s0 || e == s1 || e == s2 || e == s3;
   $CK if (en) begin if (a == 0) s0 <= d; if (a == 1) s1 <= d; if (a == 2) s2 <= d; if (a == 3) s3 <= d; end"

# A `return` ends the function: no later iteration of any loop around it runs, and the counter stays where it was.
FIRST='wire [2:0] w = d[0] ? 0 : d[1] ? 1 : d[2] ? 2 : d[3] ? 3 : 7;'
pair return_first "$IO" 'function automatic logic [2:0] f(input logic [3:0] x); for (int i = 0; i < 4; i++) if (x[i]) return 3'"'(i); return 7; endfunction assign v = f(d[3:0]);" \
  "$FIRST assign v = {29'd0, w};"
pair return_always "$IO" 'function automatic logic f(input logic x); for (int i = 0; i < 2; i++) return x ^ i[0]; endfunction assign v = f(en);' "assign v = {31'd0, en};"
pair return_itself "$IO" 'function automatic logic [7:0] f(input logic [7:0] x); f = x + 1; if (x[0]) return f; f = f + 1; endfunction assign v = f(d);' \
  "assign v = {24'd0, 8'(d + (d[0] ? 1 : 2))};"
pair return_foreach "$IO" 'function automatic logic [2:0] f(input logic [0:3] x); foreach (x[i]) if (x[i]) return 3'"'(i); return 7; endfunction assign v = f({d[0], d[1], d[2], d[3]});" \
  "$FIRST assign v = {29'd0, w};"
pair return_repeat "$IO" 'function automatic logic [2:0] f(input logic [3:0] x); int i; i = 0; repeat (4) begin i = i + 1; if (x[i-1]) return 3'"'(i - 1); end return 7; endfunction assign v = f(d[3:0]);" \
  "$FIRST assign v = {29'd0, w};"
pair return_nested "$IO" 'function automatic logic [3:0] f(input logic [3:0] x); logic [3:0] n; n = 0;
   for (int i = 0; i < 2; i++) begin for (int j = 0; j < 2; j++) begin if (x[2*i+j]) return n + 4'"'(j); n = n + 4'd3; end n = n + 4'd1; end return n; endfunction assign v = f(d[3:0]);" \
  "assign v = d[0] ? 0 : d[1] ? 4 : d[2] ? 7 : d[3] ? 11 : 14;"
pair return_or_break "$IO" 'function automatic logic [3:0] f(input logic [3:0] x, input logic [3:0] y); int i;
   for (i = 0; i < 4; i++) begin if (x[i]) return 4'"'(i); if (y[i]) break; end return 4'(8 + i); endfunction assign v = f(d[3:0], e[3:0]);" \
  "assign v = d[0] ? 0 : e[0] ? 8 : d[1] ? 1 : e[1] ? 9 : d[2] ? 2 : e[2] ? 10 : d[3] ? 3 : e[3] ? 11 : 12;"
# A register that only the reset arm writes has the clock of its process.
pair reset_arm_clock "$IO" "logic [7:0] x, y; assign v = {x, y}; always_ff @(posedge ck2) if (rst) x <= 8'h5a; else y <= d;" \
  "logic [7:0] x, y; assign v = {x, y}; always_ff @(posedge ck2) x <= rst ? 8'h5a : x; always_ff @(posedge ck2) if (!rst) y <= d;"
pair reset_arm_edge "$IO" "logic x, y; assign v = {x, y}; always_ff @(negedge clk) if (rst) x <= 1; else if (0) x <= en; $CK y <= x;" \
  "logic x, y; assign v = {x, y}; always_ff @(negedge clk) x <= rst | x; $CK y <= x;"
pair reset_arm_bits "$IO" "logic [3:0] x; assign v = x; always_ff @(posedge ck2 or posedge rst) if (rst) x <= 9; else x[1:0] <= d[1:0];" \
  "logic [1:0] x, y; assign v = {y, x}; always_ff @(posedge ck2 or posedge rst) if (rst) x <= 1; else x <= d[1:0]; always_ff @(posedge ck2 or posedge rst) if (rst) y <= 2; else y <= y;"
# Some bits of a latch are never written: the rest is one latch.
pair latch_other_bits "$IO" "logic [7:0] x; assign v = {x[7:6], x[2]}; always_latch if (en) begin x[2] = d[0]; x[7:6] = 3; end else if (c) begin x[2] = e[0]; x[7:6] = e[2:1]; end" \
  "logic [2:0] x; assign v = x; always_latch if (en || c) x = en ? {2'd3, d[0]} : {e[2:1], e[0]};"

# A level-sensitive process that leaves no input value without a write holds nothing, although no single path shows it.
pair every_select "$IO" "$S4 logic [7:0] y; assign v = y; always_comb for (int i = 0; i < 4; i++) s[i] = d ^ 8'(i); always @* for (int i = 0; i < 4; i++) if (a == i) y = s[i];" \
  "assign v = {24'd0, d ^ {6'd0, a}};"
pair by_value "$IO" "logic [7:0] y; assign v = y; always @* begin if (a == 0) y = d; if (a == 1) y = ~d; if (a == 2) y = d + 1; if (a == 3) y = e; end" \
  "wire [7:0] y = a == 0 ? d : a == 1 ? ~d : a == 2 ? d + 8'd1 : e; assign v = {24'd0, y};"
pair past_the_end "$IO" "logic [2:0] x; logic [7:0] y; assign v = {21'd0, x, y}; always @(posedge clk) begin x = d[2:0]; x[a] = e[0]; y <= d >> x; end" \
  "logic [2:0] x; logic [7:0] y; assign v = {21'd0, x, y}; wire [2:0] m = 3'd1 << a; wire [2:0] n = (d[2:0] & ~m) | (e[0] ? m : 3'd0);
   $CK begin x <= n; y <= d >> n; end"
pair table_once "$IO" "logic [3:0] col [4]; integer i, n; assign v = col[a];
   always @* begin n = 0; for (i = 0; i < 16; i = i + 1) if (i[0] + i[1] + i[2] + i[3] == 3 && n < 4) begin col[n] = i[3:0]; n = n + 1; end end" \
  "assign v = a == 0 ? 7 : a == 1 ? 11 : a == 2 ? 13 : 14;"
pair real_latch "$IO" "logic [7:0] y; assign v = y; always @* for (int i = 0; i < 3; i++) if (a == i) y = d ^ 8'(i);" \
  "logic [7:0] y; assign v = y; always_latch if (a != 3) y = d ^ {6'd0, a};"
# The paths of a latch process write different bits: each group of bits opens when it is written.
pair latch_loop "$IO" "$S4 $O4 always_latch for (int i = 0; i < 4; i++) if (d[i]) s[i] = e;" \
  "$S4 $O4 always_latch if (d[0]) s[0] = e; always_latch if (d[1]) s[1] = e; always_latch if (d[2]) s[2] = e; always_latch if (d[3]) s[3] = e;"
pair latch_bits "$IO" "logic [7:0] x; assign v = x; always @* begin if (en) x = d; x[7:4] = e[3:0]; end" \
  "logic [3:0] x; assign v = {24'd0, e[3:0], x}; always_latch if (en) x = d[3:0];"
pair latch_field "$IO" "struct packed {logic [6:0] n; logic f;} x; assign v = x;
   always_latch unique case (a) 0: x = d; 1: begin x = e; x.f = c; end 2: x.f = c; default: x = ~d; endcase" \
  "logic [6:0] n; logic f; assign v = {24'd0, n, f}; always_comb f = a == 0 ? d[0] : a == 3 ? ~d[0] : c;
   always_latch if (a != 2) n = a == 0 ? d[7:1] : a == 1 ? e[7:1] : ~d[7:1];"
pair latch_reads "$IO" "logic [7:0] x, y; assign v = {16'd0, y, x}; always @* begin if (en) x[3:0] = d[3:0]; y = x; if (c) x = e; end" \
  "logic [3:0] h, l; assign v = {16'd0, h, en ? d[3:0] : l, h, l}; always_latch if (c) h = e[7:4]; always_latch if (en | c) l = c ? e[3:0] : d[3:0];"
# The values between two writes of one run are the process's own, on a latch too.
pair latch_steps "$IO" "logic [7:0] t, x, y; assign v = {t, x, y}; always @* begin x = 0; y = 0; if (en) begin t = d ^ e; x = t; t = d & e; y = t; end end" \
  "logic [7:0] t; assign v = {t, en ? d ^ e : 8'd0, en ? d & e : 8'd0}; always_latch if (en) t = d & e;"
pair latch_then "$IO" "logic [7:0] t, y; assign v = {t, y}; always @* begin if (en) t = d; y = t; if (c) begin t = ~d; y = t ^ y; end end" \
  "logic [7:0] t; wire [7:0] u = en ? d : t; assign v = {t, c ? ~d ^ u : u}; always_latch if (en || c) t = c ? ~d : d;"
pair work_values "$IO" "logic [7:0] t, y; logic f; assign v = y; always @* begin y = 0; if (en) begin f = a > e[1:0]; if (f) begin t = d - e; y = t; end end else begin t = e; y = t + 1; end end" \
  "wire [7:0] y = en ? (a > e[1:0] ? d - e : 8'd0) : e + 8'd1; assign v = {24'd0, y};"
pair known_arm "$IO" "localparam P = 1; logic [3:0] s; assign v = s; assign s[1:0] = d[1:0]; $CK case (P) 0: s[0] <= d[3]; 1: s[2] <= d[2]; default: s <= d; endcase
   $CK if (en && P) s[3] <= d[3]; else if (!P) s[1] <= 0;" \
  "logic x, y; assign v = {28'd0, y, x, d[1:0]}; $CK begin x <= d[2]; if (en) y <= d[3]; end"
pair steps_by_two "$IO" "logic [7:0] s; assign v = s; assign s[0] = d[0]; assign s[2] = d[2]; assign s[4] = d[4]; assign s[6] = d[6];
   $CK begin automatic int j = 1; repeat (4) begin s[j] <= d[j] ^ e[j]; j += 2; end end" \
  "logic w, x, y, z; assign v = {24'd0, z, d[6], y, d[4], x, d[2], w, d[0]}; $CK begin w <= d[1] ^ e[1]; x <= d[3] ^ e[3]; y <= d[5] ^ e[5]; z <= d[7] ^ e[7]; end"
pair any_pattern "$IO" "localparam logic [7:0] P [2] = '{8'b1?0?_0000, 8'h33}; assign v = e inside {P};" \
  "assign v = {31'd0, (e[7] && !e[5] && e[3:0] == 0) || e == 8'h33};"
pair lockup "$IO" "logic [3:0] s; assign v = s; $CK s[0] <= d[0]; always_latch if (!clk) s[1] = s[0]; $CK s[3:2] <= {s[1], s[1]};" \
  "logic x, y, z; assign v = {28'd0, z, z, y, x}; $CK x <= d[0]; always_latch if (!clk) y = x; $CK z <= y;"
# A grid of instances, each driving one entry that the next one reads.
pair grid "$IO" "logic [7:0] s [3][2]; for (genvar r = 0; r < 2; r++) for (genvar k = 0; k < 2; k++) grid_pe u(.clk, .x(s[r][k]), .y(d[4*r +: 4]), .z(s[r+1][k]));
   for (genvar k = 0; k < 2; k++) assign s[0][k] = e + 8'(k); assign v = {s[2][1], s[2][0], s[1][a[0]]};" \
  "logic [7:0] x0, x1, y0, y1; assign v = {8'd0, y1, y0, a[0] ? x1 : x0}; $CK begin x0 <= e + d[3:0]; x1 <= e + 8'd1 + d[3:0]; y0 <= x0 + d[7:4]; y1 <= x1 + d[7:4]; end"
echo 'module grid_pe(input clk, input [7:0] x, input [3:0] y, output logic [7:0] z); always_ff @(posedge clk) z <= x + y; endmodule' >>"$W/grid.sv"
# Whole entries and pieces of them, by position and by field.
ITEM='typedef struct packed {logic v; logic [2:0] a; logic [3:0] d;} item;'
NEXT="$CK begin s0 <= nx(s0, 0); s1 <= nx(s1, 1); s2 <= nx(s2, 2); s3 <= nx(s3, 3); end"
pair entry_and_field "$IO" "$ITEM item [3:0] s; assign v = s; $CK begin if (en) s[a] <= d; if (c) s[e[1:0]].a <= e[7:5]; end" \
  "$R4 function [7:0] nx(input [7:0] o, input [1:0] i); nx = en && a == i ? d : o; if (c && e[1:0] == i) nx[6:4] = e[7:5]; endfunction $NEXT"
pair field_then_entry "$IO" "$ITEM item [3:0] s; assign v = s; $CK begin for (int n = 0; n < 4; n++) if (e[n]) s[n].v <= 0; if (en) s[a] <= d; end" \
  "$R4 function [7:0] nx(input [7:0] o, input [1:0] i); nx = o; if (e[i]) nx[7] = 0; if (en && a == i) nx = d; endfunction $NEXT"
pair shift_and_piece "$IO" "logic [3:0][7:0] s; assign v = s; $CK begin if (c) s[a][3:0] <= d[3:0]; if (en) s <= {s[2:0], e}; end" \
  "$R4 function [7:0] nx(input [7:0] o, input [1:0] i); nx = c && a == i ? {o[7:4], d[3:0]} : o; endfunction
   $CK begin s0 <= en ? e : nx(s0, 0); s1 <= en ? s0 : nx(s1, 1); s2 <= en ? s1 : nx(s2, 2); s3 <= en ? s2 : nx(s3, 3); end"
pair pieces_on_two_clocks "$IO" "$S4 assign v = s[a]; $CK if (en) s[a][7:3] <= d[7:3]; always @(posedge ck2) if (c) s[e[1:0]][2:0] <= e[7:5];" \
  "logic [4:0] h [4]; logic [2:0] l [4]; assign v = {24'd0, h[a], l[a]}; $CK if (en) h[a] <= d[7:3]; always @(posedge ck2) if (c) l[e[1:0]] <= e[7:5];"
# '=' in a clocked process: the later reads of the run see the new entries, everyone else the old ones.
pair packed_steps "$IO" "logic [1:0][7:0] s; logic [7:0] q; logic h; assign v = {h, q}; $CK begin s = {s[0], d}; q <= s[1]; h <= ^s; end" \
  "logic [7:0] o, q; logic h; assign v = {23'd0, h, q}; $CK begin o <= d; q <= o; h <= ^{o, d}; end"
pair packed_whole "$IO" "logic [1:0][1:0] s; logic h; assign v = {h, s}; $CK begin s[0] = d[1:0]; if (en) s[1] = d[3:2]; h <= s == 4'd9; end" \
  "logic [1:0] x, y; logic h; wire [1:0] n = en ? d[3:2] : y; assign v = {27'd0, h, y, x}; $CK begin x <= d[1:0]; y <= n; h <= {n, d[1:0]} == 4'd9; end"
# A register assigned to itself takes back an earlier write of the same run.
pair stall "$IO" "logic [7:0] q; logic [7:0] m [2]; assign v = {m[1], m[0], q}; $CK begin q <= d; m[0] <= e; m[1] <= d; if (en) q <= q; if (c) m[1] <= m[1]; if (a == 1) m <= m; end" \
  "logic [7:0] q, x, y; assign v = {8'd0, y, x, q}; $CK begin if (!en) q <= d; if (a != 1) x <= e; if (!c && a != 1) y <= d; end"
pair only_default "$IO" "logic [7:0] y; assign v = y; always_comb case (a) default: y = d ^ e; endcase" "assign v = {24'd0, d ^ e};"
# The parts of a concatenated target are written from the left: the second one selects with the new value of the first.
pair target_order "$IO" "logic [3:0] w; logic [1:0] i; assign v = {i, w}; always_comb begin i = a; w = 0; {i, w[i]} = d[2:0]; end" \
  "wire [3:0] w = {3'd0, d[0]} << d[2:1]; assign v = {26'd0, d[2:1], w};"
pair unpacked_fields "$IO" "typedef struct {logic v; logic [3:0] d;} rec; rec s, n; always_comb begin n.v = ~s.v; n.d = s.d + 4'd2; end assign s.d = d[3:0]; assign s.v = en & n.d[0]; assign v = {n.v, n.d};" \
  "wire [3:0] n = d[3:0] + 4'd2; assign v = {27'd0, ~(en & n[0]), n};"
PART='interface part_if; logic [1:0][7:0] s; modport m (output s); endinterface module part_a (part_if.m p, input [7:0] x); assign p.s[0] = x; endmodule'
pair shared_interface "$IO" "part_if i (); always_comb i.s[1] = d ^ 8'd5; part_a u(.p(i), .x(e)); assign v = i.s;" "assign v = {16'd0, d ^ 8'd5, e};"
echo "$PART" >>"$W/shared_interface.sv"
pair three_entries "$IO" "logic signed [3:0] s [3]; logic signed [7:0] y; always_comb begin y = 0; if (a != 3) y = s[a]; end assign v = {24'd0, y}; $CK begin s[0] <= d[3:0]; s[1] <= d[7:4]; s[2] <= e[3:0]; end" \
  "logic [3:0] x, y, z; wire [3:0] r = a == 0 ? x : a == 1 ? y : z; assign v = {24'd0, a == 3 ? 8'd0 : {{4{r[3]}}, r}}; $CK begin x <= d[3:0]; y <= d[7:4]; z <= e[3:0]; end"
pair full_case "$IO" "logic [7:0] s [2][2]; assign v = {s[1][1], s[1][0], s[0][1], s[0][0]};
   always_comb case (a) 0: s = '{'{d, e}, '{e, d}}; 1: s = '{'{e, e}, '{d, d}}; 2: s = '{'{d, d}, '{d, d}}; 3: s = '{'{e, d}, '{d, e}}; endcase" \
  "assign v = a == 0 ? {d, e, e, d} : a == 1 ? {d, d, e, e} : a == 2 ? {d, d, d, d} : {e, d, d, e};"
# One word of wires that depend on each other bit by bit is not a loop, also when a position is only known at run time.
pair moving_read "$IO" "logic s [4]; assign s[0] = d[0]; assign s[1] = d[1] ^ s[0]; assign s[2] = d[2]; assign s[3] = d[3] & s[en]; assign v = {s[3], s[2], s[1], s[0]};" \
  "wire x = d[1] ^ d[0]; assign v = {28'd0, d[3] & (en ? x : d[0]), d[2], x, d[0]};"

# A write into a latch changes the bits it names and leaves the pending value of the others: a position known at run time, slices
# of a signed latch, `<=` next to a bit that something else drives, a field that a whole write covers.
L4='logic s0, s1, s2, s3; assign v = {28'"'d0, s3, s2, s1, s0};"
pair latch_index "$IO" "logic [3:0] s; assign v = {28'd0, s}; always_latch if (rst) s = d[3:0]; else if (en) s[a] = e[0];" \
  "$L4 always_latch if (rst) s0 = d[0]; else if (en && a == 0) s0 = e[0]; always_latch if (rst) s1 = d[1]; else if (en && a == 1) s1 = e[0];
   always_latch if (rst) s2 = d[2]; else if (en && a == 2) s2 = e[0]; always_latch if (rst) s3 = d[3]; else if (en && a == 3) s3 = e[0];"
pair latch_slices "$IO" "logic signed [3:0] s; assign v = {28'd0, s}; always @* if (rst) begin s[1:0] = 1; s[3:2] = 2; end else if (en) s = d[3:0];" \
  "logic [3:0] s; assign v = {28'd0, s}; always_latch if (rst) s = 9; else if (en) s = d[3:0];"
pair latch_late "$IO" "logic [3:0] s; assign v = {28'd0, s}; assign s[0] = d[0]; always_latch if (rst) s[3:1] <= 5; else if (en) s[3] <= s[0];" \
  "$L4 assign s0 = d[0]; always_latch if (rst) begin s1 = 1; s2 = 0; end always_latch if (rst) s3 = 1; else if (en) s3 = d[0];"
pair latch_record "$IO" "$HALVES rec s; assign v = {24'd0, s}; always_latch if (en) begin if (c) s = d; else s.x[a] = e[0]; end" \
  "logic [3:0] x, y; assign v = {24'd0, x, y}; always_latch if (en & c) y = d[3:0]; always_latch if (en & (c | a == 0)) x[0] = c ? d[4] : e[0];
   always_latch if (en & (c | a == 1)) x[1] = c ? d[5] : e[0]; always_latch if (en & (c | a == 2)) x[2] = c ? d[6] : e[0]; always_latch if (en & (c | a == 3)) x[3] = c ? d[7] : e[0];"
# Each field is evaluated before the first one is stored.
pair swapped_fields "$IO" "$HALVES rec s; assign v = {24'd0, s}; always_comb begin s = d; if (en) s = '{x: s.y, y: s.x}; end" "assign v = {24'd0, en ? {d[3:0], d[7:4]} : d};"
# A clock that is a bit of a vector: `s <= s` takes the last write back, a bit that nobody writes needs no clock (and does not
# take the net called `clock`), and a record that only the asynchronous reset loads is one register.
CKS='wire [1:0] cks = {ck2, clk};'
pair hold_all "$IO" "$CKS logic [3:0] s; assign v = {28'd0, s}; always_ff @(posedge cks[1]) begin s <= e[3:0]; if (en) s <= s; end" \
  "logic [3:0] s; assign v = {28'd0, s}; always_ff @(posedge ck2) if (!en) s <= e[3:0];"
pair unwritten_bit "$IO" "$CKS wire clock = clk; logic [1:0] s; logic q; assign v = {30'd0, s[1], q}; always_ff @(posedge cks[1]) s[1] <= d[0]; always_ff @(posedge clock) q <= d[1];" \
  "logic s, q; assign v = {30'd0, s, q}; always_ff @(posedge ck2) s <= d[0]; $CK q <= d[1];"
pair reset_record "$IO" "$CKS $HALVES rec s; logic q; assign v = {23'd0, s, q}; always_ff @(posedge cks[1] or posedge rst) if (rst) s <= 8'h5a; else q <= d[0];" \
  "logic [7:0] s; logic q; assign v = {23'd0, s, q}; always_ff @(posedge ck2 or posedge rst) if (rst) s <= 8'h5a; else s <= s; always_ff @(posedge ck2) if (!rst) q <= d[0];"
# The reset arm names the entries inside a concatenation.
pair reset_together "$IO" "logic [3:0][2:0] s; assign v = {20'd0, s}; $AR {s[3], s[2], s[1], s[0]} <= 12'h123; else if (en) s[a] <= d[2:0];" \
  "logic [2:0] s0, s1, s2, s3; assign v = {20'd0, s3, s2, s1, s0}; $AR s0 <= 3; else if (en && a == 0) s0 <= d[2:0]; $AR s1 <= 4; else if (en && a == 1) s1 <= d[2:0];
   $AR s2 <= 4; else if (en && a == 2) s2 <= d[2:0]; $AR s3 <= 0; else if (en && a == 3) s3 <= d[2:0];"
# A whole write that only holds does not take the reset with it.
pair reset_and_hold "$IO" "logic [1:0][3:0] s; assign v = {24'd0, s}; $AR begin s[1] <= 1; s[0] <= 9; end else begin s <= s; s[0][1] <= d[3]; s[1] <= e[3:0]; end" \
  "logic [3:0] s0, s1; assign v = {24'd0, s1, s0}; $AR s0 <= 9; else s0[1] <= d[3]; $AR s1 <= 1; else s1 <= e[3:0];"
# A gate that is constant is no reset of the latch.
pair constant_gate "$IO" "localparam P = 1; wire lock = 0; logic [3:0] s, t; assign v = {24'd0, t, s}; always_latch if (P) s = 9; else if (en) s = d[3:0]; always_latch if (lock) t = 9; else if (en) t = e[3:0];" \
  "logic [3:0] t; assign v = {24'd0, t, 4'd9}; always_latch if (en) t = e[3:0];"
# A shift by nearly 2^31 leaves the sign, or nothing.
pair far_shift "$IO" "wire signed [7:0] x = d; wire signed [15:0] y = x >>> 2147483640; assign v = {8'd0, y[11:4], y[7:0], e >> 2147483640};" "assign v = {8'd0, {16{d[7]}}, 8'd0};"
# A partly constant field chosen by a constant bit still fits its place in a concatenation.
pair constant_choice "$IO" "wire signed [3:0] m = 2; wire signed [3:0] n = ~{d[4], 3'd1}; assign v = {24'd0, (m[n[1:0]] ? 4'sd5 : n), 4'd0};" "assign v = {24'd0, !d[4], 3'd6, 4'd0};"
# A negative constant in an unsigned sum or product has all the bits of its type.
pair negative_constant "$IO" "localparam int M = -1; localparam int P = -3; assign v = {28'd0, (d[3:0] + M) == e[3:0], (d[3:0] * P) == 32'hFFFFFFFA, (d[3:0] * P) > e, (8'sb11111111 + d[3:0]) >= e};" \
  "wire [31:0] m = {28'd0, d[3:0]} + 32'hffffffff; wire [31:0] p = {28'd0, d[3:0]} * 32'hfffffffd; wire [7:0] n = {4'd0, d[3:0]} + 8'hff; assign v = {28'd0, m == {28'd0, e[3:0]}, p == 32'hfffffffa, p > {24'd0, e}, n >= e};"

# `x = x` holds: a latch does not load there.
pair latch_self_part "$IO" "logic [7:0] x; assign v = x; always_latch if (en) x[3:0] = d[3:0]; else if (c) x = e; else x = x;" \
  "logic [3:0] h, l; assign v = {24'd0, h, l}; always_latch if (!en & c) h = e[7:4]; always_latch if (en | c) l = en ? d[3:0] : e[3:0];"
pair latch_self_whole "$IO" "logic [7:0] x, y; assign v = {16'd0, y, x}; always_latch if (en) x = d; else x = x; always_latch case (a) 0: y = d; 1: y = e; default: y[7:0] = y[7:0]; endcase" \
  "logic [7:0] x, y; assign v = {16'd0, y, x}; always_latch if (en) x = d; always_latch if (!a[1]) y = a[0] ? e : d;"
pair latch_self_loop "$IO" "logic [7:0] x; assign v = x; always @* begin automatic int n; n = 2; if (en) for (int i = 0; i < n; i++) x = d + 8'(i); else x = x; end" \
  "logic [7:0] x; assign v = x; always_latch if (en) x = d + 8'd1;"
# The whole of an unpacked array written with `=`: each entry gets its own value.
pair whole_constant "$IO" "logic [7:0] s [2]; assign v = {16'd0, s[1], s[0]}; $CK if (en) s = '{8'h12, 8'h34}; else if (c) s = '{d, e};" \
  "logic [7:0] x, y; assign v = {16'd0, y, x}; $CK if (en) begin x <= 8'h12; y <= 8'h34; end else if (c) begin x <= d; y <= e; end"
pair whole_then_entry "$IO" "logic [7:0] s [2]; assign v = {16'd0, s[1], s[0]}; $CK begin s = '{8'h12, 8'h34}; if (en) s[a[0]] = d; end" \
  "logic [7:0] x, y; assign v = {16'd0, y, x}; $CK begin x <= en & !a[0] ? d : 8'h12; y <= en & a[0] ? d : 8'h34; end"

refused() {  # NAME CODE STATEMENTS [DECL [OTHER_MODULES]]
  cat >"$W/$1.sv" <<SV
module $1($PORTS, output [7:0] q);
  ${4:-logic [7:0] s [4];}
  $3
  assign q = s[a];
endmodule
${5:-}
SV
  "$LHD" compile "$W/$1.sv" --reader slang --top "$1" --emit "verilog:$W/$1.v" --emit "diagnostics:$W/$1.jsonl" --workdir "$W/$1.w" -q >"$W/$1.log" 2>&1
  local rc=$?
  [ $rc != 0 ] && grep -q "\"code\":\"$2\"" "$W/$1.jsonl"
  echo $? >"$W/$1.verdict"
}
check() {
  local side phase=()
  case "$1" in reset_and_hold | reset_together) phase=(--set formal.phase=full) ;; esac  # the reset is what they are about
  for side in "$1" "${1}_ref"; do
    "$LHD" compile "$W/$side.sv" --reader slang --top "$1" --emit-dir "lg:$W/$side.lg" --emit "diagnostics:$W/$side.jsonl" --workdir "$W/$side.w" -q >"$W/$side.log" 2>&1 ||
      echo "$side does not compile"
    grep -o '"code":"[^"]*"' "$W/$side.jsonl" | grep -vE 'negative-shift|ShiftCountOverflow'  # said of each int that selects a bit, and of a far shift
  done >"$W/$1.said"
  "$LHD" --set lhd.jobs=1 lec --ref "lg:$W/${1}_ref.lg" --impl "lg:$W/$1.lg" --top "$1" --set formal.effort=proof --set formal.simfail_run=false \
    "${phase[@]}" --workdir "$W/$1.lec" >"$W/$1.lec.log" 2>&1
  grep -oE "^lec: '[^']*' [A-Z]+(-[a-z]+)?" "$W/$1.lec.log" | tail -1 | sed 's/.* //' >"$W/$1.verdict"
}
export -f check
export LHD W
printf '%s\n' "${NAMES[@]}" | xargs -P 8 -I{} bash -c 'check {}'
refused part_reset unsupported-partial-async-reset "assign s[0] = d; $AR s[1] <= 3; $RUN" &
refused latch_feeds_itself latch-contract 'always_latch if (en) s[0] = s[0] + d;' &
refused two_writers multiple-clock-drivers "always @(posedge clk) s[a] = d; always @(posedge ck2) s[a] = e;" &
refused lost_z unsupported-release-storage "wire [7:0] n; assign s[0] = en ? d : 'z; $CK s[1] <= e; assign n = s[0]; assign n = en ? 'z : e; wire [7:0] m = n;" &
refused shared_register unsupported-shared-net "part_if i (); $CK i.s[1] <= d; part_a u(.p(i), .x(e)); always_comb s[0] = i.s[a[0]];" '' "$PART" &
refused real_loop comb-loop "assign s[0] = s[a] ^ d; assign s[1] = d; assign s[2] = e; assign s[3] = d;" &
refused too_big mixed-drivers "assign s[0] = d; $CK s[1] <= s[0];" 'logic [7:0] s [200000];' &
refused reset_after_reset async-reset-priority "always_ff @(posedge clk or posedge rst or posedge rst2) if (rst) ; else if (rst2) s <= 1; else s <= d[3:0];" 'logic [3:0] s;' &
wait
for n in "${NAMES[@]}"; do
  v=$(cat "$W/$n.verdict")
  if [ "$n" = pipe_late ]; then
    [[ "$v" == REFUTED* ]]; say $? "a registered entry 0 is refuted ($v)"
  else
    [[ "$v" == PROVEN-* ]] && [ ! -s "$W/$n.said" ]; say $? "$n is equivalent to one variable per entry ($v $(tr '\n' ' ' <"$W/$n.said"))"
  fi
done
for n in part_reset latch_feeds_itself two_writers lost_z shared_register real_loop too_big reset_after_reset; do
  [ "$(cat "$W/$n.verdict")" = 0 ]; say $? "$n is refused"
done
exit $fail
