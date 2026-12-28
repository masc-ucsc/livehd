#!/usr/bin/env bash
set -euo pipefail
# M3 self-test: unbounded invariants, proved by sym_verify
# (pass/lean/tools/proof/sym_verify.lean). Refinement with stuttering is
# tested by refmap_selftest.sh (sym_refmap).
#
# Small RTL fixtures, each through the real flow (yosys-slang -> LGraph ->
# DCERT4), then:
#   cnt10  mod-10 counter
#     c <= 9                      PROVED (k=1); also with the check re-building
#                                 the obligations (`rebuild`), closed (`closed`),
#                                 on the plain memory interpreter (`route:plain`),
#                                 and as the F2 theorem file (`emit:`), compiled;
#                                 closed and emitted also on ir and vc (`runInvKOn`)
#     c != 9                      NOT K-INDUCTIVE at k=1; COUNTEREXAMPLE at k=10
#     c == 0 while reset held     PROVED (k=1); NOT K-INDUCTIVE without the assumption
#     candidates c != 9, c <= 9   one specialization; the first is not
#                                 1-inductive, the second PROVED
# Every PROVED is the verified check (Sym.runInvKOf / Sym.runConjTOf, by
# default through *_of_obls over the obligations already built)
# accepting LRAT proofs from the untrusted solver. A run with several
# attempts is judged by its LAST verdict line.
#
#   ram4 / ram4b  a 4-word RAM; writes never store 0xff (ram4b: except into word 0)
#     word 0 != 0xff              PROVED (k=1) / COUNTEREXAMPLE (base); closed on every
#                                 route, and emitted on vc, compiled
#
# The symbolic semantics of operators the routes used to refuse (fp's mulI / divI / modI;
# Op_GetMask / Op_SetMask with a mask that is an input, on every route). Each has a PROVED case
# and a mutation that must fail:
#   mul4   q = a*b: q[0] == a[0]&b[0] PROVED, q[0] == a[0]|b[0] COUNTEREXAMPLE;
#          the registered product <= 225 PROVED
#   udiv4  unsigned q = a/b, r = a - q*b: when b != 0, q <= a and r < b PROVED;
#          q < a COUNTEREXAMPLE
#   sdiv4  signed q = a/b: the sign of a nonzero q is sign(a) xor sign(b), except -8/-1, PROVED;
#          without the exception COUNTEREXAMPLE
#   rem3   signed a % 3 (truncated): a negative a gives a negative or zero remainder, -2 <= r <= 2,
#          -1 % 3 == -1, and the registered remainder read signed is > -3, PROVED; the sign bit
#          is never set, r >= 0, and -1 % 3 == 2 (Euclidean), each COUNTEREXAMPLE
#   bulk_ok / bulk_bad (built by tests/gen_gap_certs.lean; Op_MemLoad and Op_MemToBus): cert_trace
#     route:fp with fpmem:tree and with fpmem:chain prints route:ir's 40 lines on a random stimulus
#   getmask_sym / setmask_sym (built by tests/gen_gap_certs.lean): when the input mask equals
#          0xA5, the result equals that of the constant mask 0xA5 (output 0) PROVED; compared
#          with 0xA4 (output 1) COUNTEREXAMPLE
#   bulk_ok / bulk_bad: a whole-memory load from a bus, read back onto a bus, equals the bus
#          PROVED; with the load enable an input COUNTEREXAMPLE (on fp: mulI / divI / modI by
#          powers of two)
#   ram12  a 12-entry RAM addressed by {ptr, wid} (two 2-bit fields, Vortex's ipdom stack), read
#          and written past its last entry. The yosys reader drops such a write, reads 0 there,
#          and gives the Memory cell the clamped address `index < 12 ? index : 0`, which
#          pass.bitwidth proves inside the array. A read past the end is 0, and entry 0 never
#          holds 0xff although every write past the end stores 0xff (the clamp sends that address
#          to entry 0), PROVED; a read of entry 11 is 0 COUNTEREXAMPLE
#   mul4 bad_lsb on ir with sf:1 wf:1: fp cannot specialize the replay simulator, so the run
#          is COUNTEREXAMPLE NOT REPLAYED and names that reason (not "did not reproduce")
#   tests/fp_symbolic.lean checks fp's symbolic primitives and terms against evalPrim / evalFuel.
#   tests/mem_addr_check.lean checks DCERT4's memory depth and the load-time address check.
# Every verdict is compared whole, with the exit code it promises (0 PROVED, 1 COUNTEREXAMPLE /
# NOT K-INDUCTIVE / NOT INDUCTIVE, 4 REFUSED, 5 SOLVER FAILED, 6 CHECK REJECTED, 7 NOT REPLAYED, 8
# NO COUNTEREXAMPLE UP TO); control: the not-replayed run expected as a counterexample fails.
# Options: route:var and route:plain (closed, and emitted: runInvKV, runInvK), theorem files with
# an output (asm:) and an input (in:) assumption, an assumed input value out of range (REFUSED),
# usage and option errors (exit 2, no RESULT), conj: with emit: (refused, exit 2, no file).
# A lying solver (UNSAT with an empty proof) gives CHECK REJECTED on every route, closed, and
# conj:, also on a true property; a solver that answers nothing SOLVER FAILED; solver: naming the
# toolchain's cadical PROVED. sym_probe: every route built (sim:all), census and diag with no
# drift on fp, census on ir, fp's route:var and route:plain; out of fuel refused (exit 4); usage.
# The default route is vc (`sim:` absent); a run naming closed / emit: / route: and no sim: uses fp.
# ROUTES (default "fp ir vc"): every sym_verify case that names no `emit:` or `route:` also
# runs on the IR and VC symbolic routes (`sim:ir`, `sim:vc`) and must give the same verdict
# (`closed` included: each route's closed check). `emit:` on ir and vc is tested by name.
#
# SYM_NAT=<dir with a native sym_verify> uses it; otherwise the
# drivers run interpreted against formal/lean/.olean-dev (build it with
# formal/lean/.build-proj.sh). The Lean toolchain pin lives in formal/lean.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/master_port/sym_selftest}"
LHD="${LHD:-$ROOT/bazel-bin/lhd/lhd}"
SYM_NAT="${SYM_NAT:-}"
[[ -x "$LHD" ]] || { echo "build //lhd:lhd first" >&2; exit 2; }
# the drivers run on a build of these sources: .olean-dev (and the natives under SYM_NAT), or the test would pass on old code
bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" || exit 1
[[ -z "$SYM_NAT" ]] || bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" "$SYM_NAT" sym_verify sym_probe || exit 1
rm -rf -- "$OUT"
mkdir -p "$OUT"

cat > "$OUT/cnt10.sv" <<'EOF'
module cnt10(input clk, input rst, output ok_good, output ok_bad, output [3:0] c_o);
  reg [3:0] c;
  always @(posedge clk) if (rst || c == 4'd9) c <= 4'd0; else c <= c + 4'd1;
  assign ok_good = (c <= 4'd9);
  assign ok_bad  = (c != 4'd9);
  assign c_o = c;
endmodule
EOF
# M8 conjunctive induction: two counters kept in step, and a delayed copy.
# eq_ok holds only with a_ok in range; lag_ok also needs itself (en = 0 holds).
cat > "$OUT/pair.sv" <<'EOF'
module pair(input clk, input rst, input en,
            output a_ok, output b_ok, output eq_ok, output lag_ok, output [3:0] a_o);
  reg [3:0] a;    // 0..9, counting up
  reg [3:0] b;    // (10 - a) mod 10, counting down
  reg [3:0] a_d;  // a, one enabled step late
  always @(posedge clk) begin
    if (rst) begin a <= 4'd0; b <= 4'd0; a_d <= 4'd0; end
    else if (en) begin
      a   <= (a == 4'd9) ? 4'd0 : a + 4'd1;
      b   <= (b == 4'd0) ? 4'd9 : b - 4'd1;
      a_d <= a;
    end
  end
  assign a_ok   = a <= 4'd9;
  assign b_ok   = b <= 4'd9;
  assign eq_ok  = (a == 4'd0) ? (b == 4'd0) : ({1'b0, a} + {1'b0, b} == 5'd10);
  assign lag_ok = a_d <= 4'd9;
  assign a_o = a;
endmodule
EOF
printf '%s\n' 'a_ok a_ok' 'b_ok b_ok' 'eq_ok eq_ok' 'lag_ok lag_ok' > "$OUT/pair_all.spec"
printf '%s\n' 'a_ok a_ok hyps: a_ok' 'b_ok b_ok hyps: b_ok' 'eq_ok eq_ok hyps: eq_ok a_ok' \
  'lag_ok lag_ok hyps: lag_ok a_ok' > "$OUT/pair_min.spec"
printf '%s\n' 'a_ok a_ok hyps: a_ok' 'b_ok b_ok hyps: b_ok' 'eq_ok eq_ok hyps: eq_ok' \
  'lag_ok lag_ok hyps: lag_ok a_ok' > "$OUT/pair_missing.spec"
printf '%s\n' 'a_ok a_ok' 'never !a_ok' > "$OUT/pair_false.spec"
# M8 register facts and case splits: two cores running one FSM, core B's states
# encoded one higher; their data registers are equal, checked per joint state.
cat > "$OUT/twocore.sv" <<'EOF'
module twocore(input clk, input rst, input go, input [7:0] x, output [7:0] dA_o, output [7:0] dB_o);
  reg [1:0] sA; reg [7:0] dA;
  always @(posedge clk) begin
    if (rst) begin sA <= 2'd0; dA <= 8'd0; end
    else begin
      sA <= (sA == 2'd0) ? (go ? 2'd1 : 2'd0) : (sA == 2'd1) ? 2'd2 : 2'd0;
      if (sA == 2'd1) dA <= dA + x;
      else if (sA == 2'd2) dA <= dA ^ x;
    end
  end
  reg [1:0] sB; reg [7:0] dB;
  always @(posedge clk) begin
    if (rst) begin sB <= 2'd1; dB <= 8'd0; end
    else begin
      case (sB)
        2'd2: sB <= 2'd3;
        2'd3: sB <= 2'd1;
        default: sB <= go ? 2'd2 : 2'd1;
      endcase
      dB <= (sB == 2'd2) ? x + dB : (sB == 2'd3) ? x ^ dB : dB;
    end
  end
  assign dA_o = dA;
  assign dB_o = dB;
endmodule
EOF
printf '%s\n' 's_dom oneof sA=0,sB=0;sA=0,sB=1;sA=1,sB=2;sA=2,sB=3' 'd_eq eq dA dB split: s_dom' > "$OUT/tc_split.spec"
printf '%s\n' 's_dom oneof sA=0,sB=0;sA=0,sB=1;sA=1,sB=2;sA=2,sB=2;sA=2,sB=3' 'd_eq eq dA dB split: s_dom' > "$OUT/tc_bad.spec"
cat > "$OUT/ram4.sv" <<'EOF'
module ram4(input clk, input we, input [1:0] wa, input [7:0] wd, output ok, output [7:0] w0_o);
  reg [7:0] mem [0:3];
  always @(posedge clk) if (we) mem[wa] <= (wd == 8'hff) ? 8'hfe : wd;
  assign w0_o = mem[0];
  assign ok = mem[0] != 8'hff;
endmodule
EOF
cat > "$OUT/ram4b.sv" <<'EOF'
module ram4b(input clk, input we, input [1:0] wa, input [7:0] wd, output ok, output [7:0] w0_o);
  reg [7:0] mem [0:3];
  always @(posedge clk) if (we) mem[wa] <= (wd == 8'hff && wa != 2'd0) ? 8'hfe : wd;
  assign w0_o = mem[0];
  assign ok = mem[0] != 8'hff;
endmodule
EOF
cat > "$OUT/mul4.sv" <<'EOF'
module mul4(input clk, input [3:0] a, input [3:0] b, output ok_lsb, output bad_lsb, output ok_max,
            output [7:0] p_o);
  wire [7:0] q = a * b;
  reg [7:0] p;
  always @(posedge clk) p <= a * b;
  assign ok_lsb = q[0] == (a[0] & b[0]);
  assign bad_lsb = q[0] == (a[0] | b[0]);
  assign ok_max = p <= 8'd225;
  assign p_o = p;
endmodule
EOF
cat > "$OUT/udiv4.sv" <<'EOF'
module udiv4(input clk, input [3:0] a, input [3:0] b, output ok_q, output ok_r, output bad_q,
             output [3:0] q_o);
  wire [3:0] q = a / b;
  wire [3:0] r = a - q * b;  // the exporter refuses `%` by a divisor that can be zero
  reg [3:0] qr;
  always @(posedge clk) qr <= q;
  assign ok_q = (b == 4'd0) | (q <= a);
  assign ok_r = (b == 4'd0) | (r < b);
  assign bad_q = (b == 4'd0) | (q < a);
  assign q_o = qr;
endmodule
EOF
cat > "$OUT/sdiv4.sv" <<'EOF'
module sdiv4(input clk, input signed [3:0] a, input signed [3:0] b, output ok_sign,
             output bad_sign, output [3:0] q_o);
  wire signed [3:0] q = a / b;
  reg [3:0] qr;
  always @(posedge clk) qr <= q;
  assign ok_sign = (b == 4'sb0000) | (q == 4'sb0000) | ((a == 4'sb1000) & (b == 4'sb1111))
                   | (q[3] == (a[3] ^ b[3]));
  assign bad_sign = (b == 4'sb0000) | (q == 4'sb0000) | (q[3] == (a[3] ^ b[3]));
  assign q_o = qr;
endmodule
EOF
# r is also compared signed (r >= 0, r == -1): the yosys reader keeps the sign of a signed `%`
# (inou/yosys yosys_rem_sign_test; it used to compare r unsigned, so bad_pos was PROVED).
cat > "$OUT/rem3.sv" <<'EOF'
module rem3(input clk, input signed [3:0] a, output ok_neg, output ok_rng, output ok_tr,
            output ok_reg, output bad_pos, output bad_sign, output bad_eu, output [3:0] r_o);
  wire signed [3:0] r = a % 4'sd3;
  reg [3:0] rr;
  always @(posedge clk) rr <= r;
  assign ok_neg = ~a[3] | r[3] | (r == 4'd0);
  assign ok_rng = (r > -4'sd3) & (r < 4'sd3);
  assign ok_tr = (a != 4'sb1111) | (r == 4'sb1111);
  assign ok_reg = $signed(rr) > -4'sd3;
  assign bad_pos = r >= 4'sd0;
  assign bad_sign = ~r[3];
  assign bad_eu = (a != 4'sb1111) | (r == 4'sd2);
  assign r_o = rr;
endmodule
EOF
# A depth that is not a power of two: the address reaches 12..15 (see the header).
cat > "$OUT/ram12.sv" <<'EOF'
module ram12(input clk, input we, input [1:0] wp, input [1:0] ww, input [7:0] wd,
             input [1:0] rp, input [1:0] rw, output ok_rd, output ok_w0, output bad_rd, output [7:0] rd_o);
  wire [3:0] wa = {wp, ww};
  wire [3:0] ra = {rp, rw};
  reg [7:0] mem [0:11];
  always @(posedge clk) if (we) mem[wa] <= (wa >= 4'd12) ? 8'hff : (wd == 8'hff) ? 8'hfe : wd;
  wire [7:0] rd = mem[ra];
  assign ok_rd = (ra < 4'd12) | (rd == 8'd0);
  assign ok_w0 = mem[0] != 8'hff;
  assign bad_rd = (ra < 4'd11) | (rd == 8'd0);
  assign rd_o = rd;
endmodule
EOF

for d in cnt10 pair twocore ram4 ram4b mul4 udiv4 sdiv4 rem3 ram12; do
  "$LHD" compile "$OUT/$d.sv" --reader yosys-slang --top "$d" --set yosys.setundef=zero --set yosys.split_registers=false \
    --emit-dir "lg:$OUT/${d}_lg" --workdir "$OUT/${d}_cw" > "$OUT/$d.compile.log" 2>&1 \
    || { tail -5 "$OUT/$d.compile.log"; echo "FAIL: compile $d"; exit 1; }
  "$LHD" compile "lg:$OUT/${d}_lg" --top "$d" --workdir "$OUT/${d}_lw" --emit-dir "lean:$OUT/${d}_lean" \
    --set formal.lean.mode=verified_compiler > "$OUT/$d.lean.log" 2>&1 \
    || { grep -o '"message":"[^"]*' "$OUT/$d.lean.log" | head -3; echo "FAIL: certificate $d"; exit 1; }
done

ROUTES="${ROUTES:-fp ir vc}"
# the IR and VC symbolic steps against eval_op and interpretDesign, operator by operator and
# step by step (tests/native_symbolic.lean)
(cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/tests/native_symbolic.lean") \
  > "$OUT/native_symbolic.log" 2>&1 && grep -q '^PASS native symbolic' "$OUT/native_symbolic.log" \
  || { tail -5 "$OUT/native_symbolic.log"; echo "FAIL: native_symbolic"; exit 1; }
echo "ok: $(tail -1 "$OUT/native_symbolic.log")"
# fp's symbolic primitives and terms against the concrete semantics (tests/fp_symbolic.lean)
(cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/tests/fp_symbolic.lean") \
  > "$OUT/fp_symbolic.log" 2>&1 && grep -q '^PASS fp symbolic' "$OUT/fp_symbolic.log" \
  || { tail -5 "$OUT/fp_symbolic.log"; echo "FAIL: fp_symbolic"; exit 1; }
echo "ok: $(tail -1 "$OUT/fp_symbolic.log")"
# DCERT4: the memory depth and the load-time address check, and DCERT3 refused by its magic
# (tests/mem_addr_check.lean)
(cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/tests/mem_addr_check.lean") \
  > "$OUT/mem_addr_check.log" 2>&1 && grep -q '^PASS mem_addr_check' "$OUT/mem_addr_check.log" \
  || { tail -5 "$OUT/mem_addr_check.log"; echo "FAIL: mem_addr_check"; exit 1; }
echo "ok: $(tail -1 "$OUT/mem_addr_check.log")"
# FastBV's GetMask fast form against GetMask's definition, wide masks included
# (tests/getmask_fast_check.lean)
(cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/tests/getmask_fast_check.lean") \
  > "$OUT/getmask_fast_check.log" 2>&1 && grep -q '^PASS getmask_fast' "$OUT/getmask_fast_check.log" \
  || { tail -5 "$OUT/getmask_fast_check.log"; echo "FAIL: getmask_fast_check"; exit 1; }
echo "ok: $(tail -1 "$OUT/getmask_fast_check.log")"
# FastBV's wide-value fast forms (SHL, SRA, Sext, the signed value, bitwise operators, the
# reduction) against the definitions, 0 to 4096 bits, ir's and vc's operators
# (tests/wide_fast_check.lean)
(cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/tests/wide_fast_check.lean") \
  > "$OUT/wide_fast_check.log" 2>&1 && grep -q '^PASS wide_fast' "$OUT/wide_fast_check.log" \
  || { tail -5 "$OUT/wide_fast_check.log"; echo "FAIL: wide_fast_check"; exit 1; }
echo "ok: $(tail -1 "$OUT/wide_fast_check.log")"
# vc's optimizer and its checker: what it drops and shares, refused certificates, a RAM run
# optimized against unoptimized (tests/residual_opt_check.lean)
(cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/tests/residual_opt_check.lean") \
  > "$OUT/residual_opt_check.log" 2>&1 && grep -q '^PASS residual_opt' "$OUT/residual_opt_check.log" \
  || { tail -5 "$OUT/residual_opt_check.log"; echo "FAIL: residual_opt_check"; exit 1; }
echo "ok: $(tail -1 "$OUT/residual_opt_check.log")"
# vc's incremental step: incremental runs against full runs, a RAM included
# (tests/residual_inc_check.lean)
(cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/tests/residual_inc_check.lean") \
  > "$OUT/residual_inc_check.log" 2>&1 && grep -q '^PASS residual_inc' "$OUT/residual_inc_check.log" \
  || { tail -5 "$OUT/residual_inc_check.log"; echo "FAIL: residual_inc_check"; exit 1; }
echo "ok: $(tail -1 "$OUT/residual_inc_check.log")"
# the drivers' stimulus readers: the input table against inputAt, the array-built reader
# against the list-appending one (tests/stim_tab_check.lean)
(cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/tests/stim_tab_check.lean") \
  > "$OUT/stim_tab_check.log" 2>&1 && grep -q '^PASS stim_tab' "$OUT/stim_tab_check.log" \
  || { tail -5 "$OUT/stim_tab_check.log"; echo "FAIL: stim_tab_check"; exit 1; }
echo "ok: $(tail -1 "$OUT/stim_tab_check.log")"
# certificates no Verilog front end emits (symbolic masks, whole-memory load)
(cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/tests/gen_gap_certs.lean" "$OUT/gap") \
  > "$OUT/gen_gap_certs.log" 2>&1 || { tail -5 "$OUT/gen_gap_certs.log"; echo "FAIL: gen_gap_certs"; exit 1; }
# the whole-memory load and pack (Op_MemLoad, Op_MemToBus) with fp's memory images as trees and as
# chains (the interpreter's loadR/packR and loadW/packW): cert_trace prints route:ir's lines
awk 'BEGIN { srand(5); print "stim v1"; for (k = 0; k < 40; k++) for (j = 0; j < 4; j++)
  printf "at %d in %d 32 %d\n", k, j, int(rand() * 4294967296) }' > "$OUT/gap/bulk.stim"
for c in bulk_ok bulk_bad; do
  for r in "route:ir" "route:fp fpmem:tree" "route:fp fpmem:chain"; do
    # shellcheck disable=SC2086
    (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run Futamura_Projection_Scripts/cert_trace.lean \
      "$OUT/gap/$c.dcert" 40 "$OUT/gap/bulk.stim" edges:third $r) > "$OUT/gap/$c.${r//[: ]/_}.txt" 2>&1 \
      || { tail -3 "$OUT/gap/$c.${r//[: ]/_}.txt"; echo "FAIL: cert_trace $c $r"; exit 1; }
  done
  [[ $(grep -c '^STEP' "$OUT/gap/$c.route_ir.txt") == 40 ]] || { echo "FAIL: $c: route:ir did not print 40 steps"; exit 1; }
  for m in tree chain; do
    cmp -s <(grep '^STEP' "$OUT/gap/$c.route_ir.txt") <(grep '^STEP' "$OUT/gap/$c.route_fp_fpmem_$m.txt") \
      || { echo "FAIL: $c: route:fp fpmem:$m differs from route:ir"; exit 1; }
  done
done
echo "ok: bulk_ok and bulk_bad (Op_MemLoad, Op_MemToBus): route:fp with trees and with chains prints route:ir's lines"
rc_of() { # the exit code a sym_verify verdict promises (sym_verify.lean: its header and `attempt`)
  case "$1" in
    "INVARIANT PROVED") echo 0 ;;
    "COUNTEREXAMPLE"|"NOT K-INDUCTIVE"|"NOT INDUCTIVE") echo 1 ;;
    "REFUSED") echo 4 ;;
    "SOLVER FAILED") echo 5 ;;
    "CHECK REJECTED") echo 6 ;;
    "COUNTEREXAMPLE NOT REPLAYED") echo 7 ;;
    "NO COUNTEREXAMPLE UP TO") echo 8 ;;
    *) echo x ;;
  esac
}
drv1() { # <driver> args... > log: the native driver under SYM_NAT, else interpreted
  local drv=$1; shift
  if [[ -n "$SYM_NAT" ]]; then "$SYM_NAT/$drv" "$@"
  else (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/proof/$drv.lean" "$@"); fi
}
run1() { # <driver> <expect> args...: the last RESULT is exactly <expect>, and the exit code is its own
  local drv=$1 expect=$2; shift 2
  local log="$OUT/run_$(( ++N )).log" rc
  drv1 "$drv" "$@" "work:$OUT/work" > "$log" 2>&1 && rc=0 || rc=$?
  local got
  got=$(grep -o 'RESULT: [A-Z -]*' "$log" | tail -1 | sed 's/RESULT: //; s/ *$//')
  if [[ "$got" != "$expect" || "$rc" != "$(rc_of "$expect")" ]]; then
    tail -6 "$log"; echo "FAIL: $drv $* -- expected '$expect' exit $(rc_of "$expect"), got '$got' exit $rc"; exit 1
  fi
  echo "ok: $drv ${*##*/} -> $got (exit $rc)"
}
fponly() { [[ " $* " == *" emit:"* || " $* " == *" route:"* ]]; }
run() { # <driver> <expect> args... : on fp, and on the other ROUTES where the case allows
  local drv=$1 expect=$2; shift 2
  local sim
  for sim in $ROUTES; do
    if [[ "$sim" == fp ]]; then
      # fp is named; a case using emit: / route: names no sim: and so checks that such a
      # run falls back to fp (the default is vc)
      if [[ "$drv" == sym_verify ]] && ! fponly "$@"; then run1 "$drv" "$expect" "$@" sim:fp
      else run1 "$drv" "$expect" "$@"; fi
      continue
    fi
    [[ "$drv" == sym_verify ]] || continue
    fponly "$@" && continue
    run1 "$drv" "$expect" "$@" "sim:$sim"
  done
}
N=0
C="$OUT/cnt10_lean/cnt10.dcert"
P="$OUT/pair_lean/pair.dcert"
run sym_verify "INVARIANT PROVED"    "$C" ok_good k:1
# no sim: given -> vc; closed (fp only) and no sim: -> fp
run1 sym_verify "INVARIANT PROVED" "$C" ok_good k:1
grep -q 'route sim:vc (the default)' "$OUT/run_$N.log" || { tail -4 "$OUT/run_$N.log"; echo "FAIL: the default route is not vc"; exit 1; }
run1 sym_verify "INVARIANT PROVED" "$C" ok_good k:1 closed
grep -q 'route sim:fp (no sim: given' "$OUT/run_$N.log" || { tail -4 "$OUT/run_$N.log"; echo "FAIL: closed did not fall back to fp"; exit 1; }
echo "ok: default route vc; closed without sim: uses fp"
run sym_verify "INVARIANT PROVED"    "$C" ok_good k:1 rebuild
run sym_verify "INVARIANT PROVED"    "$C" ok_good k:1 closed
run sym_verify "INVARIANT PROVED"    "$C" ok_good k:1 route:plain
run sym_verify "INVARIANT PROVED"    "$C" ok_good k:1 "emit:$OUT/F2cnt10.lean"
# the theorem form compiles, and its only non-standard axiom is the native one
(cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean "$OUT/F2cnt10.lean") > "$OUT/F2cnt10.out" 2>&1 \
  || { tail -5 "$OUT/F2cnt10.out"; echo "FAIL: F2 theorem file"; exit 1; }
tr '\n' ' ' < "$OUT/F2cnt10.out" | grep -Eq "'SymF2.F2cnt10.invariant' depends on axioms: \[propext, +Classical.choice, +Quot.sound, +[^],]*native_decide[^],]*\]" \
  || { cat "$OUT/F2cnt10.out"; echo "FAIL: F2 axioms"; exit 1; }
echo "ok: F2 theorem file compiles; axioms: $(tr '\n' ' ' < "$OUT/F2cnt10.out" | grep -o "invariant' depends on axioms: [^]]*]" | tr -s ' ')"
# the theorem form on ir and vc: stated over the closed runInvKOn of that route
f2_on() { # <sim> <cert> <name> args...
  local sim=$1 cert=$2 name=$3; shift 3
  run1 sym_verify "INVARIANT PROVED" "$cert" "$@" "sim:$sim" "emit:$OUT/$name.lean"
  grep -q "runInvKOn_sound via native_decide" "$OUT/run_$N.log" || { tail -3 "$OUT/run_$N.log"; echo "FAIL: $name not stated over runInvKOn"; exit 1; }
  grep -q "^theorem verdict : runInvKOn \.$sim D spec s0 pfB pfS = true := by native_decide" "$OUT/$name.lean" \
    || { echo "FAIL: $name verdict line"; exit 1; }
  (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean "$OUT/$name.lean") > "$OUT/$name.out" 2>&1 \
    || { tail -5 "$OUT/$name.out"; echo "FAIL: theorem file $name"; exit 1; }
  tr '\n' ' ' < "$OUT/$name.out" | grep -Eq "'SymF2.$name.invariant' depends on axioms: \[propext, +Classical.choice, +Quot.sound, +[^],]*native_decide[^],]*\]" \
    || { cat "$OUT/$name.out"; echo "FAIL: $name axioms"; exit 1; }
  echo "ok: $name (sim:$sim) theorem file compiles; axioms: standard + one native_decide"
}
f2_on vc "$C" V2cnt10 ok_good k:1
f2_on ir "$C" I2cnt10 ok_good k:1
# fp's other variants (route:var: runInvKV; route:plain: runInvK), checked closed and emitted
run  sym_verify "INVARIANT PROVED"    "$C" ok_good k:1 route:var
run  sym_verify "INVARIANT PROVED"    "$C" ok_good k:1 route:var closed
run  sym_verify "INVARIANT PROVED"    "$C" ok_good k:1 route:plain closed
f2_fp() { # <name> <statement head> args...: emitted on fp, compiled, axioms
  local name=$1 head=$2; shift 2
  run1 sym_verify "INVARIANT PROVED" "$@" "emit:$OUT/$name.lean"
  grep -q "^theorem verdict : $head D spec s0 pfB pfS = true := by native_decide" "$OUT/$name.lean" \
    || { echo "FAIL: $name verdict line"; exit 1; }
  (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean "$OUT/$name.lean") > "$OUT/$name.out" 2>&1 \
    || { tail -5 "$OUT/$name.out"; echo "FAIL: theorem file $name"; exit 1; }
  tr '\n' ' ' < "$OUT/$name.out" | grep -Eq "'SymF2.$name.invariant' depends on axioms: \[propext, +Classical.choice, +Quot.sound, +[^],]*native_decide[^],]*\]" \
    || { cat "$OUT/$name.out"; echo "FAIL: $name axioms"; exit 1; }
  echo "ok: $name theorem file compiles; axioms: standard + one native_decide"
}
f2_fp F2var   'runInvKV 20000 200' "$C" ok_good k:1 route:var
f2_fp F2plain 'runInvK 20000 200'  "$C" ok_good k:1 route:plain
# theorem files with assumptions: an output assumption (eq_ok is 1-inductive given a_ok: an
# enabled step takes (a, b) from (0, 0) to (1, 9), from (a, 10 - a) to (a + 1, 9 - a), from (9, 1)
# to (0, 0)) and an input assumption (reset held)
f2_on vc "$P" V2asm eq_ok asm:a_ok k:1
grep -q 'asmOut := some { out := ' "$OUT/V2asm.lean" || { echo "FAIL: V2asm states no output assumption"; exit 1; }
f2_on vc "$C" V2in '!c_o' in:rst=1 k:1
grep -q 'asmIn := \[(' "$OUT/V2in.lean" || { echo "FAIL: V2in states no input assumption"; exit 1; }
# an assumed input value its width cannot hold is refused (inAsmRangeOK)
run1 sym_verify "REFUSED"             "$C" ok_good k:1 in:rst=2
grep -q 'RESULT: REFUSED (side checks:' "$OUT/run_$N.log" || { tail -3 "$OUT/run_$N.log"; echo "FAIL: in:rst=2 not refused by the side checks"; exit 1; }
# usage and option errors: exit 2, no RESULT line
usage_err() { # <what> args...: exit 2 and no RESULT line
  local what=$1 rc; shift
  drv1 sym_verify "$@" > "$OUT/usage.log" 2>&1 && rc=0 || rc=$?
  [[ $rc == 2 ]] && ! grep -q 'RESULT:' "$OUT/usage.log" || { cat "$OUT/usage.log"; echo "FAIL: $what: exit $rc"; exit 1; }
  echo "ok: sym_verify $what -> exit 2, no RESULT"
}
usage_err "with no arguments"
usage_err "route:bogus" "$C" ok_good k:1 route:bogus "work:$OUT/work"
usage_err "init:bogus"  "$C" ok_good k:1 init:bogus "work:$OUT/work"
run sym_verify "NOT K-INDUCTIVE"     "$C" ok_bad k:1
run sym_verify "COUNTEREXAMPLE"      "$C" ok_bad k:10
run sym_verify "INVARIANT PROVED"    "$C" '!c_o' in:rst=1 k:1
run sym_verify "NOT K-INDUCTIVE"     "$C" '!c_o' k:1
run sym_verify "INVARIANT PROVED"    "$C" ok_bad,ok_good k:1
grep -q 'SUMMARY: ok_good PROVED at k=1 after 2 attempt' "$OUT/run_$N.log" || { echo "FAIL: candidate summary"; exit 1; }
run sym_verify "INVARIANT PROVED"    "$P" "conj:$OUT/pair_all.spec" jobs:4
run sym_verify "INVARIANT PROVED"    "$P" "conj:$OUT/pair_min.spec" jobs:4
run sym_verify "NOT INDUCTIVE"       "$P" "conj:$OUT/pair_missing.spec" jobs:4 replay
# the CTI is evaluated on every conjunct: eq_ok's hypotheses hold at cycle 0
# (only the left-out a_ok fails there) and eq_ok fails at cycle 1
grep -q '\[eq_ok\] counterexample: false at cycle 0 \[a_ok\], at cycle 1 \[.*eq_ok' "$OUT/run_$N.log" || { tail -5 "$OUT/run_$N.log"; echo "FAIL: step counterexample not evaluated"; exit 1; }
grep -q '\[eq_ok\] replay: hypotheses at cycle 0 true, broken at cycle 1 true' "$OUT/run_$N.log" || { tail -5 "$OUT/run_$N.log"; echo "FAIL: step counterexample not replayed"; exit 1; }
grep -q '^conjuncts FALSE at cycle 1: .*eq_ok' "$OUT/work/cti_eq_ok.txt" || { cat "$OUT/work/cti_eq_ok.txt"; echo "FAIL: counterexample report"; exit 1; }
grep -q 'not preserved under their hypotheses: \[eq_ok\]' "$OUT/run_$N.log" || { echo "FAIL: the failing conjunct is not named"; exit 1; }
grep -q '^  a = 4.ha$' "$OUT/work/cti_eq_ok.txt" || { cat "$OUT/work/cti_eq_ok.txt"; echo "FAIL: counterexample state by register name"; exit 1; }
run sym_verify "COUNTEREXAMPLE"      "$P" "conj:$OUT/pair_false.spec"
# the monolithic check of eq_ok alone is not inductive: it needs a_ok
run sym_verify "NOT K-INDUCTIVE"     "$P" eq_ok k:1
TC="$OUT/twocore_lean/twocore.dcert"
run sym_verify "INVARIANT PROVED"    "$TC" "conj:$OUT/tc_split.spec" jobs:4
grep -q '\[d_eq | sA=2,sB=3\] .*UNSAT' "$OUT/run_$N.log" || { echo "FAIL: per-case obligation not reported"; exit 1; }
run sym_verify "NOT INDUCTIVE"       "$TC" "conj:$OUT/tc_bad.spec" jobs:4
grep -q '\[d_eq | sA=2,sB=2\] counterexample: false at cycle 0 \[\], at cycle 1 \[.*d_eq' "$OUT/run_$N.log" || { tail -5 "$OUT/run_$N.log"; echo "FAIL: case counterexample not evaluated"; exit 1; }
# conj: has no theorem form: emit: is refused (exit 2), and no file is written
(drv1 sym_verify "$P" "conj:$OUT/pair_all.spec" "emit:$OUT/conj.lean" "work:$OUT/work") > "$OUT/conj_emit.log" 2>&1 && rc=0 || rc=$?
[[ $rc == 2 ]] && grep -q 'emit: is not supported with conj:' "$OUT/conj_emit.log" && [[ ! -e "$OUT/conj.lean" ]] \
  || { tail -4 "$OUT/conj_emit.log"; echo "FAIL: conj: with emit: was not refused (exit $rc)"; exit 1; }
echo "ok: conj: with emit: -> refused, exit 2, no file"
# the verified checkers refuse proofs from a lying solver: liar.sh answers UNSAT to everything
# and writes an empty LRAT file (a proof of nothing); `false` gives no answer
cat > "$OUT/liar.sh" <<'EOF2'
#!/usr/bin/env bash
# claims UNSAT and leaves an empty LRAT file: a proof of nothing ($2 is the LRAT path)
printf 's UNSATISFIABLE\n'; : > "$2"; exit 20
EOF2
chmod +x "$OUT/liar.sh"
LIAR="solver:$OUT/liar.sh"
run  sym_verify "CHECK REJECTED"      "$C" ok_bad k:1 "$LIAR"
run  sym_verify "CHECK REJECTED"      "$C" ok_bad k:1 closed "$LIAR"
run1 sym_verify "CHECK REJECTED"      "$P" "conj:$OUT/pair_missing.spec" jobs:4 "$LIAR"
# control: an empty proof proves nothing, also of a true property
run  sym_verify "CHECK REJECTED"      "$C" ok_good k:1 "$LIAR"
run1 sym_verify "SOLVER FAILED"       "$C" ok_good k:1 "solver:$(command -v false)"
grep -q 'RESULT: SOLVER FAILED (base): solver exit 1' "$OUT/run_$N.log" || { tail -3 "$OUT/run_$N.log"; echo "FAIL: the solver failure is not named"; exit 1; }
# solver: naming the cadical the toolchain ships, as the README says: the pinned toolchain's
# bin folder, found from formal/lean/lean-toolchain (not `elan which`, so it works without elan
# on PATH, as from cron)
PIN="$(tr -d ' \n' < "$ROOT/formal/lean/lean-toolchain")"
CADICAL="${ELAN_HOME:-$HOME/.elan}/toolchains/${PIN/leanprover\/lean4:/leanprover--lean4---}/bin/cadical"
[[ -x "$CADICAL" ]] || { echo "FAIL: no cadical at $CADICAL (the pinned toolchain $PIN)"; exit 1; }
run1 sym_verify "INVARIANT PROVED"    "$C" ok_good k:1 "solver:$CADICAL"
M4="$OUT/ram4_lean/ram4.dcert"
M4B="$OUT/ram4b_lean/ram4b.dcert"
run sym_verify "INVARIANT PROVED"    "$M4" ok k:1
run sym_verify "INVARIANT PROVED"    "$M4" ok k:1 closed
f2_on vc "$M4" V2ram4 ok k:1
run sym_verify "COUNTEREXAMPLE"      "$M4B" ok k:4
# operators the routes used to refuse (see the header)
MU="$OUT/mul4_lean/mul4.dcert"
run sym_verify "INVARIANT PROVED"    "$MU" ok_lsb k:1
run sym_verify "COUNTEREXAMPLE"      "$MU" bad_lsb k:1
run sym_verify "INVARIANT PROVED"    "$MU" ok_max k:1
run1 sym_verify "COUNTEREXAMPLE NOT REPLAYED" "$MU" bad_lsb k:1 base sim:ir sf:1 wf:1
grep -q 'the replay simulator could not be built (fp specialization failed' "$OUT/run_$N.log" \
  || { tail -3 "$OUT/run_$N.log"; echo "FAIL: the not-replayed result does not name its reason"; exit 1; }
# control: the same run expected as a replayed counterexample must fail (a verdict is compared
# whole, with its exit code: NOT REPLAYED, exit 7, is not COUNTEREXAMPLE, exit 1)
if ( run1 sym_verify "COUNTEREXAMPLE" "$MU" bad_lsb k:1 base sim:ir sf:1 wf:1 ) > "$OUT/control_not_replayed.log" 2>&1; then
  cat "$OUT/control_not_replayed.log"; echo "FAIL: a counterexample that did not replay passed as a counterexample"; exit 1
fi
echo "ok: control: a counterexample that did not replay fails as a counterexample"
UD="$OUT/udiv4_lean/udiv4.dcert"
run sym_verify "INVARIANT PROVED"    "$UD" ok_q k:1
run sym_verify "INVARIANT PROVED"    "$UD" ok_r k:1
run sym_verify "COUNTEREXAMPLE"      "$UD" bad_q k:1
SD="$OUT/sdiv4_lean/sdiv4.dcert"
run sym_verify "INVARIANT PROVED"    "$SD" ok_sign k:1
run sym_verify "COUNTEREXAMPLE"      "$SD" bad_sign k:1
R3="$OUT/rem3_lean/rem3.dcert"
run sym_verify "INVARIANT PROVED"    "$R3" ok_neg k:1
run sym_verify "INVARIANT PROVED"    "$R3" ok_rng k:1
run sym_verify "INVARIANT PROVED"    "$R3" ok_tr k:1
run sym_verify "INVARIANT PROVED"    "$R3" ok_reg k:1
run sym_verify "COUNTEREXAMPLE"      "$R3" bad_pos k:1
run sym_verify "COUNTEREXAMPLE"      "$R3" bad_sign k:1
run sym_verify "COUNTEREXAMPLE"      "$R3" bad_eu k:1
R12="$OUT/ram12_lean/ram12.dcert"
run sym_verify "INVARIANT PROVED"    "$R12" ok_rd k:1
run sym_verify "INVARIANT PROVED"    "$R12" ok_w0 k:1
run sym_verify "COUNTEREXAMPLE"      "$R12" bad_rd k:3
G="$OUT/gap"
run sym_verify "INVARIANT PROVED"    "$G/getmask_sym.dcert" 0 k:1
run sym_verify "COUNTEREXAMPLE"      "$G/getmask_sym.dcert" 1 k:1
run sym_verify "INVARIANT PROVED"    "$G/setmask_sym.dcert" 0 k:1
run sym_verify "COUNTEREXAMPLE"      "$G/setmask_sym.dcert" 1 k:1
run sym_verify "INVARIANT PROVED"    "$G/bulk_ok.dcert" 0 k:1
run sym_verify "COUNTEREXAMPLE"      "$G/bulk_bad.dcert" 0 k:1
# sym_probe: one symbolic step on each route without a solver (diagnostics; exit 0 when every
# requested route built its step, 4 otherwise, 2 on usage)
probe() { # <exit> <ERE> args...
  local want=$1 pat=$2; shift 2
  local log="$OUT/probe_$(( ++N )).log" rc
  drv1 sym_probe "$@" > "$log" 2>&1 && rc=0 || rc=$?
  [[ "$rc" == "$want" ]] && grep -Eq -- "$pat" "$log" || { tail -5 "$log"; echo "FAIL: sym_probe $* -- exit $rc, expected $want and /$pat/"; exit 1; }
  echo "ok: sym_probe ${*##*/} -> exit $rc"
}
probe 0 '^PROBE vc OK defs=' "$C"
grep -q '^PROBE fp OK' "$OUT/probe_$N.log" && grep -q '^PROBE ir OK' "$OUT/probe_$N.log" || { cat "$OUT/probe_$N.log"; echo "FAIL: sim:all does not probe fp, ir and vc"; exit 1; }
probe 0 '^DRIFT fp ok$' "$M4" sim:fp census diag
grep -q '^CENSUS fp ' "$OUT/probe_$N.log" && grep -q '^DIAG fp ' "$OUT/probe_$N.log" || { cat "$OUT/probe_$N.log"; echo "FAIL: no census or diag lines"; exit 1; }
probe 0 '^CENSUS ir ' "$M4" sim:ir census
probe 0 '^PROBE fp OK' "$C" sim:fp route:var
probe 0 '^PROBE fp OK' "$C" sim:fp route:plain
# control: fp out of fuel refuses (exit 4)
probe 4 '^PROBE fp REFUSED ' "$MU" sim:fp sf:1 wf:1
probe 2 '^usage: sym_probe'
echo "PASS: sym_selftest (routes: $ROUTES)"
