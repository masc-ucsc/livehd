#!/usr/bin/env bash
set -euo pipefail
# Refinement-map self-test (pass/lean/tools/proof/sym_refmap.lean).
#
# Small RTL fixtures, each through the real flow (yosys-slang -> LGraph ->
# DCERT4), then:
#   accS            spec: one channel `add`, response x, presents acc
#     spec facts                        SPEC FACTS PROVED (Moore)
#   acc1 refines accS                   an event every cycle: REFINEMENT PROVED
#   acc2 refines accS                   an event every other cycle (`adv`), a
#                                       stutter in between ranked by `rk`:
#                                       REFINEMENT PROVED
#     an event on every cycle           NOT A REFINEMENT: comm (the stutter
#                                       cycle does not add)
#     wrong map (acc <- nacc, init free) NOT A REFINEMENT: comm and obs
#     next-cycle observation            NOT A REFINEMENT: obs
#     rank stays 0                      NOT A REFINEMENT: rankLt
#     init acc = 1                      COUNTEREXAMPLE (base)
#   two             spec: channels `a`, `b` (select `sel`), each adds its
#                   response into its own register
#     spec facts                        SPEC FACTS PROVED (Moore, persist,
#                                       outC, comm for a/b)
#   ncon            a adds, b shifts the same register: SPEC FACTS FAIL
#                   (comm, outC)
#   nmoore          presents r + x, the response: SPEC FACTS FAIL (moore)
#   hs (an accumulator on the handshake v & rdy, with registers of the previous cycle that monitor
#     the handshake rule) refines accS with a causal part: its assumption output is the rule over
#     ports (`asm_port`) and acc_o changes only on a handshake (`guar`): REFINEMENT PROVED; a rule
#     without its payload part fails asm_port, a wrong guarantee fails guar#0, `reset 1` is REFUSED
#     (a causal map refines from cycle 0); the moore mode: acc_o MOORE OUTPUTS PROVED, ok_o NOT MOORE
#   the Moore-only mode (`specfacts ... moore`: Moore and persistence, no confluence): ncon
#     SPEC FACTS PROVED (its events keep each other allowed), npers and nmoore SPEC FACTS FAIL
#     (persist, moore); ncon's verdict as an F1 file (`SpecFactsMChecked`)
#   par refines two                     both events in every cycle, a then b
#   alt refines two                     b, then a on the next cycle; each
#                                       channel's stutter ranked separately
#     (par and alt order the two channels' events differently; with the
#     spec facts, Check.refmap_compose makes their streams agree)
#   par with the slots swapped          REFINEMENT PROVED (b then a: comm)
#   theorem files: par, alt and two's spec facts as F2 files (native_decide),
#     and Compose.lean, which derives in the kernel, from those three verdicts
#     (Check.start_ref, Check.refmap_compose_ref), that par and alt answered by
#     one environment show the same streams; acc2 as an F1 file (named axiom)
#   theorem files on ir and vc (`RefMapCheckedOn`, `SpecFactsCheckedOn`): par on vc, alt with the
#     implementation on vc and the spec on fp, two's spec facts on ir (F2), acc2 on vc (F1); and
#     ComposeAny.lean, which composes verdicts of different routes and statement forms
#     (Check.start_any, Check.refmap_compose_any, `.passes`)
#   F1 files on Lean literals (`lit`, `litS:`): acc2, accS (also under another module and
#     constant), par, alt and two; each imports the certificates' literal modules (their
#     certificate half, built against .olean-dev) and compiles with its #guards passing, axioms
#     standard + `checked`; ComposeLit.lean composes par/alt/two in that form; negative controls: a
#     wrong literal fails the rendering guard, a certificate file and literal swapped together the
#     design-hash guard; lit without emit:f1:, litI: on specfacts, a missing literal module and a
#     malformed litS: exit 2 before the run
#   sqS             spec: acc += x*x (a multiplier with two symbolic operands: fp's mulI)
#     spec facts                        SPEC FACTS PROVED
#   sqm refines sqS                     the square by shift-and-add: REFINEMENT PROVED
#   sqb (sqm without the x[3] term)     NOT A REFINEMENT: comm
#   acc2n refines accS (a second register holds -acc; dup_o is acc only under the invariant)
#     no inv                            NOT A REFINEMENT: obs
#     inv (acc + ndup = 0)              REFINEMENT PROVED; with `split` per case; with `active`
#     inv `oneof phase=0`               NOT INDUCTIVE (invariant), its counterexample report
#     active adv (0 at cycle 0)         COUNTEREXAMPLE (base)
#     emitted with the invariant (vc)   the theorem file compiles (pfIB, pfIS embedded)
#   acce refines accS (waits on the environment's en): `req` keeps rankSel; none, or en:0, does not
#   the default reset 1 (init free / init 0), init out0: (acc_o / nacc), a rank that rises (rankLe,
#     rankLt), Booleans and a full slice (PROVED), a 4-bit slice (obs), `group` (one comm)
#   npers (an event on a disables b): SPEC FACTS FAIL persist; ncon: outC
#   a lying solver: CHECK REJECTED on refmap (failing and true) and specfacts; `false`: SOLVER FAILED
#   cache: a second run takes every proof from work/ with a solver that fails any call; an emptied
#     cached proof is CHECK REJECTED; without cache the same run is SOLVER FAILED
# Every verdict is compared whole, with its exit code (formats/refmap.md, Results).
# Every PROVED is the verified check (Check.runRefMapOf / runSpecFactsOf)
# accepting LRAT proofs from the untrusted solver.
#
# The default route is vc (no sim:); with emit: and no sim: it is fp.
# ROUTES (default "fp ir vc"): every refmap/specfacts case without `emit:` also runs on the IR
# and VC symbolic routes (`sim:ir`, `sim:vc`, both designs) and must give the same verdict.
#
# SYM_NAT=<dir with a native sym_refmap> uses it; otherwise the driver runs
# interpreted against formal/lean/.olean-dev (build it with
# formal/lean/.build-proj.sh). The Lean toolchain pin lives in formal/lean.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/master_port/refmap_selftest}"
LHD="${LHD:-$ROOT/bazel-bin/lhd/lhd}"
SYM_NAT="${SYM_NAT:-}"
[[ -x "$LHD" ]] || { echo "build //lhd:lhd first" >&2; exit 2; }
# the drivers run on a build of these sources: .olean-dev (and the natives under SYM_NAT), or the test would pass on old code
bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" || exit 1
[[ -z "$SYM_NAT" ]] || bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" "$SYM_NAT" sym_refmap || exit 1
rm -rf -- "$OUT"
mkdir -p "$OUT"

cat > "$OUT/accS.sv" <<'EOF'
module accS(input clk, input [7:0] x, output ok, output [7:0] acc_o);
  reg [7:0] acc;
  always @(posedge clk) acc <= acc + x;
  assign ok = 1'b1;
  assign acc_o = acc;
endmodule
EOF
cat > "$OUT/acc1.sv" <<'EOF'
module acc1(input clk, input [7:0] x, output [7:0] acc_o);
  reg [7:0] acc;
  always @(posedge clk) acc <= acc + x;
  assign acc_o = acc;
endmodule
EOF
# rk: cycles of internal work before the next event; sl: the selector (0 = internal)
cat > "$OUT/acc2.sv" <<'EOF'
module acc2(input clk, input [7:0] x, output [7:0] acc_o, output adv, output rk, output sl,
            output [7:0] nacc);
  reg [7:0] acc;
  reg phase;
  always @(posedge clk) begin
    phase <= ~phase;
    if (phase) acc <= acc + x;
  end
  assign acc_o = acc;
  assign adv = phase;
  assign rk = ~phase;
  assign sl = 1'b0;
  assign nacc = acc + x;
endmodule
EOF
cat > "$OUT/two.sv" <<'EOF2'
module two(input clk, input sel, input [7:0] x, output ok, output [7:0] ra_o, output [7:0] rb_o);
  reg [7:0] ra;
  reg [7:0] rb;
  always @(posedge clk) if (sel) rb <= rb + x; else ra <= ra + x;
  assign ok = 1'b1;
  assign ra_o = ra;
  assign rb_o = rb;
endmodule
EOF2
cat > "$OUT/ncon.sv" <<'EOF2'
module ncon(input clk, input sel, input [7:0] x, output ok, output [7:0] r_o);
  reg [7:0] r;
  always @(posedge clk) if (sel) r <= {r[6:0], 1'b0}; else r <= r + x;
  assign ok = 1'b1;
  assign r_o = r;
endmodule
EOF2
cat > "$OUT/nmoore.sv" <<'EOF2'
module nmoore(input clk, input [7:0] x, output ok, output [7:0] s_o);
  reg [7:0] r;
  always @(posedge clk) r <= r + x;
  assign ok = 1'b1;
  assign s_o = r + x;
endmodule
EOF2
cat > "$OUT/par.sv" <<'EOF2'
module par(input clk, input [7:0] xa, input [7:0] xb, output [7:0] ra_o, output [7:0] rb_o);
  reg [7:0] ra;
  reg [7:0] rb;
  always @(posedge clk) begin
    ra <= ra + xa;
    rb <= rb + xb;
  end
  assign ra_o = ra;
  assign rb_o = rb;
endmodule
EOF2
cat > "$OUT/alt.sv" <<'EOF2'
module alt(input clk, input [7:0] x, output [7:0] ra_o, output [7:0] rb_o, output ph_o,
           output rk_a, output rk_b, output sl);
  reg [7:0] ra;
  reg [7:0] rb;
  reg ph;
  always @(posedge clk) begin
    ph <= ~ph;
    if (ph) ra <= ra + x; else rb <= rb + x;
  end
  assign ra_o = ra;
  assign rb_o = rb;
  assign ph_o = ph;
  assign rk_a = ~ph;
  assign rk_b = ph;
  assign sl = 1'b0;
endmodule
EOF2
cat > "$OUT/sqS.sv" <<'EOF2'
module sqS(input clk, input [3:0] x, output ok, output [7:0] acc_o);
  reg [7:0] acc;
  always @(posedge clk) acc <= acc + x * x;
  assign ok = 1'b1;
  assign acc_o = acc;
endmodule
EOF2
cat > "$OUT/sqm.sv" <<'EOF2'
module sqm(input clk, input [3:0] x, output [7:0] acc_o);
  reg [7:0] acc;
  wire [7:0] xe = {4'b0000, x};
  wire [7:0] sq = (x[0] ? xe : 8'd0) + (x[1] ? xe << 1 : 8'd0) + (x[2] ? xe << 2 : 8'd0)
                + (x[3] ? xe << 3 : 8'd0);
  always @(posedge clk) acc <= acc + sq;
  assign acc_o = acc;
endmodule
EOF2
cat > "$OUT/sqb.sv" <<'EOF2'
module sqb(input clk, input [3:0] x, output [7:0] acc_o);
  reg [7:0] acc;
  wire [7:0] xe = {4'b0000, x};
  wire [7:0] sq = (x[0] ? xe : 8'd0) + (x[1] ? xe << 1 : 8'd0) + (x[2] ? xe << 2 : 8'd0);
  always @(posedge clk) acc <= acc + sq;
  assign acc_o = acc;
endmodule
EOF2
# acc2 with a second register that holds -acc: dup_o equals acc only under the invariant
# acc + ndup = 0 (true from all-zero, kept since both move by x together); act is constant 1;
# inv_o is the invariant as an output
cat > "$OUT/acc2n.sv" <<'EOF2'
module acc2n(input clk, input [7:0] x, output [7:0] acc_o, output [7:0] dup_o, output adv,
             output rk, output sl, output act, output inv_o);
  reg [7:0] acc; reg [7:0] ndup; reg phase;
  always @(posedge clk) begin
    phase <= ~phase;
    if (phase) begin acc <= acc + x; ndup <= ndup - x; end
  end
  assign acc_o = acc; assign dup_o = 8'd0 - ndup; assign adv = phase; assign rk = ~phase;
  assign sl = 1'b0; assign act = 1'b1; assign inv_o = (acc + ndup) == 8'd0;
endmodule
EOF2
# accumulates only when the environment's enable is high: the wait is the environment's
cat > "$OUT/acce.sv" <<'EOF2'
module acce(input clk, input en, input [7:0] x, output [7:0] acc_o, output rk, output sl);
  reg [7:0] acc;
  always @(posedge clk) if (en) acc <= acc + x;
  assign acc_o = acc; assign rk = 1'b0; assign sl = 1'b1;   // selector 1: waiting on requirement 0
endmodule
EOF2
# an event on a disables b: the spec facts' persist fails
cat > "$OUT/npers.sv" <<'EOF2'
module npers(input clk, input sel, input [7:0] x, output oka, output okb, output [7:0] ra_o, output [7:0] rb_o);
  reg [7:0] ra; reg [7:0] rb; reg busy;
  always @(posedge clk) if (sel) rb <= rb + x; else begin ra <= ra + x; busy <= 1'b1; end
  assign oka = 1'b1; assign okb = ~busy; assign ra_o = ra; assign rb_o = rb;
endmodule
EOF2
# the causal part (decision 2 of the AXI plan's X2): an accumulator that adds x on the handshake
# v & rdy, with an assumption monitor of the handshake rule (valid held until ready, payload stable),
# made of registers of the previous cycle
cat > "$OUT/hs.sv" <<'EOF2'
module hs(input clk, input v, input rdy, input [7:0] x, output [7:0] acc_o, output ok_o);
  reg [7:0] acc; reg pend; reg [7:0] xq;
  always @(posedge clk) begin
    if (v & rdy) acc <= acc + x;
    pend <= v & ~rdy;
    xq <= x;
  end
  assign acc_o = acc;
  assign ok_o = ~pend | (v & (x == xq));
endmodule
EOF2
for d in accS acc1 acc2 two ncon nmoore par alt sqS sqm sqb acc2n acce npers hs; do
  "$LHD" compile "$OUT/$d.sv" --reader yosys-slang --top "$d" --set yosys.setundef=zero \
    --emit-dir "lg:$OUT/${d}_lg" --workdir "$OUT/${d}_cw" > "$OUT/$d.compile.log" 2>&1 \
    || { tail -5 "$OUT/$d.compile.log"; echo "FAIL: compile $d"; exit 1; }
  "$LHD" compile "lg:$OUT/${d}_lg" --top "$d" --workdir "$OUT/${d}_lw" --emit-dir "lean:$OUT/${d}_lean" \
    --set formal.lean.mode=verified_compiler > "$OUT/$d.lean.log" 2>&1 \
    || { grep -o '"message":"[^"]*' "$OUT/$d.lean.log" | head -3; echo "FAIL: certificate $d"; exit 1; }
done

# <name> <impl> <slot kind> <alpha output> <obs> <rank> <init>
refmap() {
  {
    [[ -n "$2" ]] && echo "impl $2_lean/$2.dcert"
    echo "spec accS_lean/accS.dcert"
    echo "reset 0"
    echo "alpha acc $4"
    echo "init acc $7"
    echo "chan add allow:ok resp:x obs:acc_o${6:+ rank:$6}"
    echo "slot add $3 resp:in:x obs:$5"
  } > "$OUT/$1.refmap"
}
refmap accS     ""   1        acc_o out:acc_o      ""    0
refmap acc1     acc1 1        acc_o out:acc_o      ""    0
refmap acc2     acc2 out:adv  acc_o out:acc_o      rk/sl 0
refmap acc2_all acc2 1        acc_o out:acc_o      rk/sl 0
refmap acc2_map acc2 out:adv  nacc  out:acc_o      rk/sl free
refmap acc2_obs acc2 out:adv  acc_o out:acc_o@next rk/sl 0
refmap acc2_rk0 acc2 out:adv  acc_o out:acc_o      sl/sl 0
refmap acc2_ini acc2 out:adv  acc_o out:acc_o      rk/sl 1
# the causal part: hs's assumption output is the handshake rule over ports (asm_port), and acc_o
# changes only on a handshake (guar); with a wrong rule (no payload part), a wrong guarantee (acc_o
# never changes), and from cycle 1 (a causal map refines from cycle 0)
hs_map() { # <name> <asm_port> <guar> [reset]
  { echo "impl hs_lean/hs.dcert"; echo "spec accS_lean/accS.dcert"; echo "reset ${4:-0}"
    echo "asm ok_o"; echo "asm_port $2"; echo "guar $3"
    echo "alpha acc acc_o"; echo "init acc 0"
    echo "chan add allow:ok resp:x obs:acc_o"; echo "slot add in:v&in:rdy resp:in:x obs:out:acc_o"; } > "$OUT/$1.refmap"
}
HS_RULE='!(in:v@prev&!in:rdy@prev)|(in:v&in:x==in:x@prev)'
HS_GUAR='(in:v@prev&in:rdy@prev)|out:acc_o==out:acc_o@prev'
hs_map hs     "$HS_RULE" "$HS_GUAR"
hs_map hs_ra  '!(in:v@prev&!in:rdy@prev)|in:v' "$HS_GUAR"
hs_map hs_g   "$HS_RULE" 'out:acc_o==out:acc_o@prev'
hs_map hs_r1  "$HS_RULE" "$HS_GUAR" 1

ROUTES="${ROUTES:-fp ir vc}"
rc_of() { # the exit code a sym_refmap verdict promises (formats/refmap.md, Results)
  case "$1" in
    "REFINEMENT PROVED"|"SPEC FACTS PROVED"|"MOORE OUTPUTS PROVED") echo 0 ;;
    "NOT A REFINEMENT"|"COUNTEREXAMPLE"|"SPEC FACTS FAIL"|"NOT INDUCTIVE"|"NOT MOORE") echo 1 ;;
    "REFUSED") echo 4 ;;
    "SOLVER FAILED") echo 5 ;;
    "CHECK REJECTED") echo 6 ;;
    *) echo x ;;
  esac
}
run1() { # <mode> <expect> <refmap> args...: the last RESULT is exactly <expect>, with its exit code
  local mode=$1 expect=$2 rm=$3; shift 3
  local log="$OUT/run_$(( ++N )).log" rc
  local file="$OUT/$rm.refmap"
  [[ "$mode" == moore ]] && file="$OUT/$rm"   # the moore mode reads a certificate
  if [[ -n "$SYM_NAT" ]]; then
    "$SYM_NAT/sym_refmap" "$mode" "$file" "$@" "work:$OUT/work_$N" > "$log" 2>&1 && rc=0 || rc=$?
  else
    (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/proof/sym_refmap.lean" \
      "$mode" "$file" "$@" "work:$OUT/work_$N") > "$log" 2>&1 && rc=0 || rc=$?
  fi
  local got
  got=$(grep -o 'RESULT: [A-Z -]*' "$log" | tail -1 | sed 's/RESULT: //; s/[ -]*$//')
  if [[ "$got" != "$expect" || "$rc" != "$(rc_of "$expect")" ]]; then
    tail -6 "$log"; echo "FAIL: $mode $rm $* -- expected '$expect' exit $(rc_of "$expect"), got '$got' exit $rc"; exit 1
  fi
  echo "ok: $mode $rm $* -> $got (exit $rc)"
}
has_last() { # <ERE>: in the last run's log
  grep -qE -- "$1" "$OUT/run_$N.log" || { tail -6 "$OUT/run_$N.log"; echo "FAIL: run $N has no line /$1/"; exit 1; }
}
run() { # <mode> <expect> <refmap> args... : on fp, and on the other ROUTES for refmap/specfacts
  local mode=$1 expect=$2 rm=$3; shift 3
  local sim
  for sim in $ROUTES; do
    if [[ "$sim" == fp ]]; then
      if [[ ( "$mode" == refmap || "$mode" == specfacts ) && " $* " != *" emit:"* ]]; then
        run1 "$mode" "$expect" "$rm" "$@" sim:fp
      else run1 "$mode" "$expect" "$rm" "$@"; fi
      continue
    fi
    [[ "$mode" == refmap || "$mode" == specfacts ]] || continue
    [[ " $* " == *" emit:"* ]] && continue
    run1 "$mode" "$expect" "$rm" "$@" "sim:$sim"
  done
}
printf '%s\n' 'spec two_lean/two.dcert' 'chan a sel:sel=0 resp:x obs:ra_o allow:ok' \
  'chan b sel:sel=1 resp:x obs:rb_o allow:ok' > "$OUT/two.refmap"
printf '%s\n' 'spec ncon_lean/ncon.dcert' 'chan a sel:sel=0 resp:x obs:r_o allow:ok' \
  'chan b sel:sel=1 obs:r_o allow:ok' > "$OUT/ncon.refmap"
printf '%s\n' 'spec nmoore_lean/nmoore.dcert' 'chan a resp:x obs:s_o allow:ok' > "$OUT/nmoore.refmap"
two_map() { # <name> <impl> <rank a> <rank b> <slot lines...>
  local nm=$1 im=$2 ra=$3 rb=$4; shift 4
  { echo "impl ${im}_lean/$im.dcert"; echo "spec two_lean/two.dcert"; echo "reset 0"
    echo "alpha ra ra_o"; echo "alpha rb rb_o"; echo "init ra 0"; echo "init rb 0"
    echo "chan a sel:sel=0 resp:x obs:ra_o allow:ok${ra:+ rank:$ra}"
    echo "chan b sel:sel=1 resp:x obs:rb_o allow:ok${rb:+ rank:$rb}"
    printf '%s\n' "$@"; } > "$OUT/$nm.refmap"
}
two_map par     par "" ""        'slot a 1 resp:in:xa obs:out:ra_o' 'slot b 1 resp:in:xb obs:out:rb_o'
two_map par_ba  par "" ""        'slot b 1 resp:in:xb obs:out:rb_o' 'slot a 1 resp:in:xa obs:out:ra_o'
two_map alt     alt rk_a/sl rk_b/sl 'slot a out:ph_o resp:in:x obs:out:ra_o' 'slot b !out:ph_o resp:in:x obs:out:rb_o'
N=0
run specfacts "SPEC FACTS PROVED"  accS
run refmap    "REFINEMENT PROVED"  acc1
# no sim: given -> vc for both designs
run1 refmap "REFINEMENT PROVED" acc1
grep -q 'impl route sim:vc (the default)' "$OUT/run_$N.log" || { tail -4 "$OUT/run_$N.log"; echo "FAIL: the default route is not vc"; exit 1; }
echo "ok: refmap default route vc"
run refmap    "REFINEMENT PROVED"  acc2
grep -q '\[rankLt add\] .*UNSAT' "$OUT/run_$N.log" || { echo "FAIL: rank obligation not reported"; exit 1; }
run refmap    "NOT A REFINEMENT"   acc2_all
grep -q 'NOT A REFINEMENT (step): \[comm acc\]' "$OUT/run_$N.log" || { tail -3 "$OUT/run_$N.log"; echo "FAIL: stutter event not caught by comm"; exit 1; }
grep -q 'acc: spec after the cycle' "$OUT/work_$N/cti_comm_acc.txt" || { cat "$OUT/work_$N/cti_comm_acc.txt"; echo "FAIL: comm counterexample report"; exit 1; }
run refmap    "NOT A REFINEMENT"   acc2_map
grep -q 'NOT A REFINEMENT (step): \[comm acc, obs add#0\]' "$OUT/run_$N.log" || { tail -3 "$OUT/run_$N.log"; echo "FAIL: wrong map not caught by comm"; exit 1; }
run refmap    "NOT A REFINEMENT"   acc2_obs
grep -q 'NOT A REFINEMENT (step): \[obs add#0\]' "$OUT/run_$N.log" || { tail -3 "$OUT/run_$N.log"; echo "FAIL: observation not caught"; exit 1; }
run refmap    "NOT A REFINEMENT"   acc2_rk0
grep -q 'NOT A REFINEMENT (step): \[rankLt add\]' "$OUT/run_$N.log" || { tail -3 "$OUT/run_$N.log"; echo "FAIL: flat rank not caught"; exit 1; }
run refmap    "COUNTEREXAMPLE"     acc2_ini
run specfacts "SPEC FACTS PROVED"  two
grep -q '\[comm a/b\] .*UNSAT' "$OUT/run_$N.log" || { echo "FAIL: the diamond obligation not reported"; exit 1; }
run specfacts "SPEC FACTS FAIL"    ncon
grep -q 'SPEC FACTS FAIL: .*comm a/b' "$OUT/run_$N.log" || { tail -3 "$OUT/run_$N.log"; echo "FAIL: non-commuting events not caught"; exit 1; }
run specfacts "SPEC FACTS FAIL"    nmoore
grep -q 'SPEC FACTS FAIL: \[moore a\]' "$OUT/run_$N.log" || { tail -3 "$OUT/run_$N.log"; echo "FAIL: non-Moore output not caught"; exit 1; }
run refmap    "REFINEMENT PROVED"  par
run refmap    "REFINEMENT PROVED"  par_ba
run refmap    "REFINEMENT PROVED"  alt
sq_map() { # <name> <impl, or "" for the spec alone>
  { [[ -n "$2" ]] && echo "impl $2_lean/$2.dcert"
    echo "spec sqS_lean/sqS.dcert"; echo "reset 0"; echo "alpha acc acc_o"; echo "init acc 0"
    echo "chan add allow:ok resp:x obs:acc_o"; echo "slot add 1 resp:in:x obs:out:acc_o"; } > "$OUT/$1.refmap"
}
sq_map sqS ""
sq_map sqm sqm
sq_map sqb sqb
run specfacts "SPEC FACTS PROVED"  sqS
run refmap    "REFINEMENT PROVED"  sqm
run refmap    "NOT A REFINEMENT"   sqb
grep -q 'NOT A REFINEMENT (step): \[comm acc\]' "$OUT/run_$N.log" || { tail -3 "$OUT/run_$N.log"; echo "FAIL: the missing partial product not caught by comm"; exit 1; }
# the directives real proofs use: inv, split, active, req (rankSel), the default reset 1,
# init out0:, group, Booleans and slices; each with a failing twin
printf '%s\n' 'same inv_o' > "$OUT/acc2n.inv"
printf '%s\n' 'same inv_o' 'ph oneof phase=0;phase=1' > "$OUT/acc2n_split.inv"
printf '%s\n' 'lo oneof phase=0' > "$OUT/acc2n_lo.inv"
nmap() { # <name> <extra lines...>: acc2n against accS, the slot observing dup_o
  local nm=$1; shift
  printf '%s\n' "impl acc2n_lean/acc2n.dcert" "spec accS_lean/accS.dcert" "reset 0" "alpha acc acc_o" \
    "init acc 0" "chan add allow:ok resp:x obs:acc_o rank:rk/sl" "slot add out:adv resp:in:x obs:out:dup_o" \
    "$@" > "$OUT/$nm.refmap"
}
nmap n_noinv
nmap n_inv   "inv acc2n.inv"
nmap n_split "inv acc2n_split.inv" "split ph"
nmap n_lo    "inv acc2n_lo.inv"
nmap n_act   "inv acc2n.inv" "active act"
nmap n_actb  "inv acc2n.inv" "active adv"
emap() { # <name> <req lines...>: acce, whose waits are the environment's (en)
  local nm=$1; shift
  printf '%s\n' "impl acce_lean/acce.dcert" "spec accS_lean/accS.dcert" "reset 0" "alpha acc acc_o" "init acc 0" \
    "chan add allow:ok resp:x obs:acc_o rank:rk/sl" "slot add in:en resp:in:x obs:out:acc_o" "$@" > "$OUT/$nm.refmap"
}
emap e_req   "req e en:1 fires:in:en"
emap e_noreq
emap e_off   "req e en:0 fires:in:en"
printf '%s\n' "impl acc1_lean/acc1.dcert" "spec accS_lean/accS.dcert" "alpha acc acc_o" "init acc free" \
  "chan add allow:ok resp:x obs:acc_o" "slot add 1 resp:in:x obs:out:acc_o" > "$OUT/acc1_r1.refmap"
sed 's/^init acc free$/init acc 0/' "$OUT/acc1_r1.refmap" > "$OUT/acc1_r1z.refmap"
refmap acc2_o0   acc2 out:adv            acc_o out:acc_o      rk/sl  out0:acc_o
refmap acc2_o0b  acc2 out:adv            acc_o out:acc_o      rk/sl  out0:nacc
refmap acc2_rkup acc2 out:adv            acc_o out:acc_o      adv/sl 0
refmap acc2_bool acc2 '(out:adv&1)|0'    acc_o out:acc_o[0:8] rk/sl  0
refmap acc2_sl4  acc2 'out:adv==1'       acc_o out:acc_o[0:4] rk/sl  0
two_map par_g par "" "" 'slot a 1 resp:in:xa obs:out:ra_o' 'slot b 1 resp:in:xb obs:out:rb_o' 'group ra,rb'
printf '%s\n' 'spec npers_lean/npers.dcert' 'chan a sel:sel=0 resp:x obs:ra_o allow:oka' \
  'chan b sel:sel=1 resp:x obs:rb_o allow:okb' > "$OUT/npers.refmap"
# without the invariant dup_o = -ndup is free in an arbitrary state: only obs fails
run refmap    "NOT A REFINEMENT"   n_noinv;   has_last 'NOT A REFINEMENT \(step\): \[obs add#0\]'
run refmap    "REFINEMENT PROVED"  n_inv;     has_last 'invariant: 1 conjunct\(s\) PROVED'
run refmap    "REFINEMENT PROVED"  n_split;   has_last '\[obs add#0 \| phase=1\] .*UNSAT'; has_last '\[obs add#0 \| all zero\] .*UNSAT'
# phase alternates: `oneof phase=0` holds at cycle 0 and is not inductive; its report is written
run refmap    "NOT INDUCTIVE"      n_lo;      has_last 'NOT INDUCTIVE \(invariant\): \[lo\]'
grep -q '^conjuncts FALSE at cycle 1: \[lo\]' "$OUT/work_$N/cti_inv_lo.txt" \
  || { cat "$OUT/work_$N/cti_inv_lo.txt"; echo "FAIL: no counterexample report for the invariant"; exit 1; }
run refmap    "REFINEMENT PROVED"  n_act;     has_last '\[active\] .*UNSAT'
# adv is 0 at cycle 0: `active adv` fails the base
run refmap    "COUNTEREXAMPLE"     n_actb
# the rank stays 0 while the selector names requirement 0: `req e en:1` keeps it enabled
run refmap    "REFINEMENT PROVED"  e_req;     has_last '\[rankSel add\] .*UNSAT'; has_last ' 1 requirement\(s\)'
run refmap    "NOT A REFINEMENT"   e_noreq;   has_last 'NOT A REFINEMENT \(step\): \[rankSel add\]'
run refmap    "NOT A REFINEMENT"   e_off;     has_last 'NOT A REFINEMENT \(step\): \[rankSel add\]'
# the default reset 1: the map at cycle 1 is x(0), so init acc 0 fails and free holds
run refmap    "REFINEMENT PROVED"  acc1_r1;   has_last 'commutation group\(s\), reset 1$'
run refmap    "COUNTEREXAMPLE"     acc1_r1z
# init out0: the map at reset is an output at cycle 0 (acc_o holds; nacc = x(0) does not)
run refmap    "REFINEMENT PROVED"  acc2_o0
run refmap    "COUNTEREXAMPLE"     acc2_o0b
# a rank equal to phase rises in the stutter cycle
run refmap    "NOT A REFINEMENT"   acc2_rkup; has_last 'NOT A REFINEMENT \(step\): \[rankLe add, rankLt add\]'
# Booleans and slices: the same slot written another way; a 4-bit slice is not the 8-bit word
run refmap    "REFINEMENT PROVED"  acc2_bool
run refmap    "NOT A REFINEMENT"   acc2_sl4;  has_last 'NOT A REFINEMENT \(step\): \[obs add#0\]'
run refmap    "REFINEMENT PROVED"  par_g;     has_last '\[comm ra,rb\] .*UNSAT'
run specfacts "SPEC FACTS FAIL"    npers;     has_last 'SPEC FACTS FAIL: .*persist a/b'
run specfacts "SPEC FACTS FAIL"    ncon;      has_last 'SPEC FACTS FAIL: .*outC a/b'
# the Moore-only mode (Moore and persistence, no confluence: a memory spec): ncon's events do not
# commute but keep each other allowed, so it passes; npers and nmoore still fail
run specfacts "SPEC FACTS PROVED"  ncon moore;   has_last 'RESULT: SPEC FACTS PROVED -- moore mode'
run specfacts "SPEC FACTS FAIL"    npers moore;  has_last 'SPEC FACTS FAIL: \[persist a/b'
run specfacts "SPEC FACTS FAIL"    nmoore moore; has_last 'SPEC FACTS FAIL: \[moore a\]'
# the causal part: the assumption output's port formula and a guarantee, from the assumptions up to
# the cycle before (RefMapFactsC); the controls fail on the target they break
run refmap    "REFINEMENT PROVED"  hs;     has_last '\[asm_port\] .*UNSAT'; has_last '\[guar#0\] .*UNSAT'
run refmap    "NOT A REFINEMENT"   hs_ra;  has_last 'NOT A REFINEMENT \(step\): \[asm_port\]'
run refmap    "NOT A REFINEMENT"   hs_g;   has_last 'NOT A REFINEMENT \(step\): \[guar#0\]'
run refmap    "REFUSED"            hs_r1;  has_last 'REFUSED \(map side conditions'
# the per-output Moore check (decision 3): hs's acc_o is a register, ok_o reads the inputs
run1 moore "MOORE OUTPUTS PROVED" hs_lean/hs.dcert out:acc_o
run1 moore "NOT MOORE"            hs_lean/hs.dcert out:acc_o,ok_o; has_last 'NOT MOORE: \[ok_o\]'
# the verified checkers refuse proofs from a lying solver (an empty LRAT file proves nothing),
# also of a true refinement; a solver that gives no answer is SOLVER FAILED
cat > "$OUT/liar.sh" <<'EOF2'
#!/usr/bin/env bash
# claims UNSAT and leaves an empty LRAT file: a proof of nothing ($2 is the LRAT path)
printf 's UNSATISFIABLE\n'; : > "$2"; exit 20
EOF2
chmod +x "$OUT/liar.sh"
run refmap    "CHECK REJECTED"     acc2_all "solver:$OUT/liar.sh"
run refmap    "CHECK REJECTED"     acc1     "solver:$OUT/liar.sh"
run specfacts "CHECK REJECTED"     ncon     "solver:$OUT/liar.sh"
run1 refmap   "SOLVER FAILED"      acc1     "solver:$(command -v false)"
has_last 'RESULT: SOLVER FAILED \(invariant base\): solver exit 1'
# cache: a second run takes every proof from work/ (the solver `false` would fail any call); a
# cached proof emptied is refused by the check; without cache the same run fails at the solver
W="$OUT/cache_work"; FALSE="solver:$(command -v false)"
run1 refmap   "REFINEMENT PROVED"  n_split sim:vc "work:$W"
run1 refmap   "REFINEMENT PROVED"  n_split sim:vc cache "$FALSE" "work:$W"
f=$(ls -S "$W"/rm_*.lrat | head -1); : > "$f"
run1 refmap   "CHECK REJECTED"     n_split sim:vc cache "$FALSE" "work:$W"
run1 refmap   "SOLVER FAILED"      n_split sim:vc "$FALSE" "work:$W"
# theorem files and the composition, compiled against formal/lean/.olean-dev
T="$OUT/thm"
run refmap    "REFINEMENT PROVED"  par "emit:f2:$T/F2par.lean"
run refmap    "REFINEMENT PROVED"  alt "emit:f2:$T/F2alt.lean"
run specfacts "SPEC FACTS PROVED"  two "emit:f2:$T/F2two.lean"
run refmap    "REFINEMENT PROVED"  acc2 "emit:f1:$T/F1acc2.lean"
run specfacts "SPEC FACTS PROVED"  ncon moore "emit:f1:$T/F1nconM.lean"
run refmap    "REFINEMENT PROVED"  hs "emit:f1:$T/F1hs.lean"
grep -q 'cz := some' "$T/F1hs.lean" || { echo "FAIL: the causal part is not in the theorem file"; exit 1; }
grep -q 'axiom checked : SpecFactsMChecked ' "$T/F1nconM.lean" || { echo "FAIL: the moore mode's statement is not SpecFactsMChecked"; exit 1; }
lean_c() { (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev:$T" lean "$@"); }
for f in F2par F2alt F2two F1acc2 F1nconM F1hs; do
  lean_c -R "$T" -o "$T/$f.olean" "$T/$f.lean" > "$T/$f.out" 2>&1 \
    || { tail -5 "$T/$f.out"; echo "FAIL: theorem file $f"; exit 1; }
done
axioms() { tr '\n' ' ' < "$1" | grep -o "depends on axioms: \[[^]]*\]" | tr -s ' '; }
for f in F2par F2alt F2two; do
  [[ "$(axioms "$T/$f.out")" == "depends on axioms: [propext, Classical.choice, Quot.sound, verdict._native.native_decide.ax_1_1]" ]] \
    || { cat "$T/$f.out"; echo "FAIL: $f axioms"; exit 1; }
done
for f in F1acc2 F1nconM F1hs; do
  [[ "$(axioms "$T/$f.out")" == "depends on axioms: [propext, Classical.choice, Quot.sound, checked]" ]] \
    || { cat "$T/$f.out"; echo "FAIL: $f axioms"; exit 1; }
done
grep -q 'proofs: [0-9]* LRAT proofs, [0-9]* bytes, sha256 [0-9a-f]\{64\}' "$T/F1acc2.lean" || { echo "FAIL: F1 provenance"; exit 1; }
echo "ok: theorem files compile; F2 axioms: standard + one native_decide each; F1: the named verdict"
cat > "$T/Compose.lean" <<'EOF2'
/- par and alt order the events of channels a and b differently (both in one cycle, a then b;
or b, then a on the next cycle). Both refine the spec `two`, whose facts hold. So, answered by
the same environment, they show the same streams on both channels, in interpretDesign's
semantics. Kernel-checked from the three verdicts. -/
import F2par
import F2alt
import F2two
open Compiler Projection HDLProof HDLProof.Check

namespace RefMapDemo

abbrev A := RefMapF2.F2par.DI
abbrev B := RefMapF2.F2alt.DI
abbrev spA := RefMapF2.F2par.spec
abbrev spB := RefMapF2.F2alt.spec

theorem same_streams {insA insB : Nat → RuntimeInput}
    (hinsA : ∀ n, (insA n).toList.map BV.width = spA.inv.inW)
    (hinsB : ∀ n, (insB n).toList.map BV.width = spB.inv.inW)
    {E : Theory.Env Nat (List Int) (List Int)}
    (hEA : ImplObeysR A spA (StateM.denote RefMapF2.F2par.s0) insA E)
    (hEB : ImplObeysR B spB (StateM.denote RefMapF2.F2alt.s0) insB E) :
    ∀ nA nB x, Theory.PrefixAgree (implStreamR A spA (StateM.denote RefMapF2.F2par.s0) insA x nA)
      (implStreamR B spB (StateM.denote RefMapF2.F2alt.s0) insB x nB) := by
  have hsF : SameSpec RefMapF2.F2two.spec spA := ⟨rfl, rfl, rfl⟩
  have hs : SameSpec spA spB := ⟨rfl, rfl, rfl⟩
  -- no cycle assumptions
  have hgA : ∀ n, GoodR A spA (StateM.denote RefMapF2.F2par.s0) insA n := fun _ _ _ => by
    rw [show spA.inv.asmOut = none from rfl, show spA.inv.asmIn = [] from rfl]
    simp [HDLProof.Sym.asmBit, HDLProof.Sym.inAsmOK]
  have hgB : ∀ n, GoodR B spB (StateM.denote RefMapF2.F2alt.s0) insB n := fun _ _ _ => by
    rw [show spB.inv.asmOut = none from rfl, show spB.inv.asmIn = [] from rfl]
    simp [HDLProof.Sym.asmBit, HDLProof.Sym.inAsmOK]
  -- both maps start at ra = rb = 0
  have hstart := start_ref RefMapF2.F2par.checked RefMapF2.F2alt.checked hs hinsA hinsB (hgA _) (hgB _)
    (fun k hk => by
      have hk' : k < 2 := hk
      rcases (show k = 0 ∨ k = 1 by omega) with rfl | rfl <;> exact Or.inl ⟨0, rfl, rfl⟩)
  exact refmap_compose_ref RefMapF2.F2par.checked RefMapF2.F2alt.checked RefMapF2.F2two.checked
    hsF hs hinsA hinsB hgA hgB hstart hEA hEB

#print axioms same_streams

end RefMapDemo
EOF2
lean_c "$T/Compose.lean" > "$T/Compose.out" 2>&1 || { tail -5 "$T/Compose.out"; echo "FAIL: composition"; exit 1; }
[[ "$(axioms "$T/Compose.out")" == "depends on axioms: [propext, Classical.choice, Quot.sound, RefMapF2.F2alt.verdict._native.native_decide.ax_1_1, RefMapF2.F2par.verdict._native.native_decide.ax_1_1, RefMapF2.F2two.verdict._native.native_decide.ax_1_1]" ]] \
  || { cat "$T/Compose.out"; echo "FAIL: composition axioms"; exit 1; }
echo "ok: composition par/alt kernel-checked; axioms: standard + the three verdicts' native_decide"
# theorem files on ir and vc, and verdicts of different routes composed
run1 refmap    "REFINEMENT PROVED"  par sim:vc "emit:f2:$T/V2par.lean"
run1 refmap    "REFINEMENT PROVED"  alt simI:vc simS:fp "emit:f2:$T/M2alt.lean"
run1 specfacts "SPEC FACTS PROVED"  two sim:ir "emit:f2:$T/I2two.lean"
run1 refmap    "REFINEMENT PROVED"  acc2 sim:vc "emit:f1:$T/V1acc2.lean"
grep -q '^theorem checked : RefMapCheckedOn \.vc \.vc DI DS spec s0 := ' "$T/V2par.lean" || { echo "FAIL: V2par statement"; exit 1; }
grep -q '^theorem checked : RefMapCheckedOn \.vc (\.fp 20000 200) DI DS spec s0 := ' "$T/M2alt.lean" || { echo "FAIL: M2alt statement"; exit 1; }
grep -q '^theorem checked : SpecFactsCheckedOn \.ir DS spec := ' "$T/I2two.lean" || { echo "FAIL: I2two statement"; exit 1; }
grep -q '^axiom checked : RefMapCheckedOn \.vc \.vc DI DS spec s0$' "$T/V1acc2.lean" || { echo "FAIL: V1acc2 statement"; exit 1; }
grep -q '^  routes: impl sim:vc, spec sim:vc$' "$T/V1acc2.lean" || { echo "FAIL: F1 routes"; exit 1; }
for f in V2par M2alt I2two V1acc2; do
  lean_c -R "$T" -o "$T/$f.olean" "$T/$f.lean" > "$T/$f.out" 2>&1 \
    || { tail -5 "$T/$f.out"; echo "FAIL: theorem file $f"; exit 1; }
done
for f in V2par M2alt I2two; do
  [[ "$(axioms "$T/$f.out")" == "depends on axioms: [propext, Classical.choice, Quot.sound, verdict._native.native_decide.ax_1_1]" ]] \
    || { cat "$T/$f.out"; echo "FAIL: $f axioms"; exit 1; }
done
[[ "$(axioms "$T/V1acc2.out")" == "depends on axioms: [propext, Classical.choice, Quot.sound, checked]" ]] \
  || { cat "$T/V1acc2.out"; echo "FAIL: V1acc2 axioms"; exit 1; }
echo "ok: theorem files on ir and vc (and mixed) compile; F2 axioms: standard + one native_decide each; F1: the named verdict"
# the theorem file of a map with an invariant (its proofs pfIB, pfIS embedded), on vc
run1 refmap "REFINEMENT PROVED" n_inv sim:vc "emit:f2:$T/V2inv.lean"
grep -q '^def pfIS : List (List ByteArray) := \[\[hexBytes "[0-9a-f]' "$T/V2inv.lean" || { echo "FAIL: V2inv embeds no invariant proof"; exit 1; }
lean_c -R "$T" -o "$T/V2inv.olean" "$T/V2inv.lean" > "$T/V2inv.out" 2>&1 || { tail -5 "$T/V2inv.out"; echo "FAIL: theorem file V2inv"; exit 1; }
[[ "$(axioms "$T/V2inv.out")" == "depends on axioms: [propext, Classical.choice, Quot.sound, verdict._native.native_decide.ax_1_1]" ]] \
  || { cat "$T/V2inv.out"; echo "FAIL: V2inv axioms"; exit 1; }
echo "ok: the theorem file of a map with an invariant compiles; axioms: standard + one native_decide"
cat > "$T/ComposeAny.lean" <<'EOF2'
/- The composition of Compose.lean, from verdicts of three routes: par on vc, alt with the
implementation on vc and the spec on fp, the spec facts on ir. Each verdict gives the route-free
`RefMapPasses` / `SpecFactsPass` (`.passes`). A second theorem mixes the fp form (F2par, F2two)
with the route form (M2alt). Kernel-checked from the verdicts. -/
import V2par
import M2alt
import I2two
import F2par
import F2two
open Compiler Projection HDLProof HDLProof.Check

namespace RefMapDemoAny

abbrev A := RefMapF2.V2par.DI
abbrev B := RefMapF2.M2alt.DI
abbrev spA := RefMapF2.V2par.spec
abbrev spB := RefMapF2.M2alt.spec

theorem same_streams_any {insA insB : Nat → RuntimeInput}
    (hinsA : ∀ n, (insA n).toList.map BV.width = spA.inv.inW)
    (hinsB : ∀ n, (insB n).toList.map BV.width = spB.inv.inW)
    {E : Theory.Env Nat (List Int) (List Int)}
    (hEA : ImplObeysR A spA (StateM.denote RefMapF2.V2par.s0) insA E)
    (hEB : ImplObeysR B spB (StateM.denote RefMapF2.M2alt.s0) insB E) :
    ∀ nA nB x, Theory.PrefixAgree (implStreamR A spA (StateM.denote RefMapF2.V2par.s0) insA x nA)
      (implStreamR B spB (StateM.denote RefMapF2.M2alt.s0) insB x nB) := by
  have hsF : SameSpec RefMapF2.I2two.spec spA := ⟨rfl, rfl, rfl⟩
  have hs : SameSpec spA spB := ⟨rfl, rfl, rfl⟩
  have hgA : ∀ n, GoodR A spA (StateM.denote RefMapF2.V2par.s0) insA n := fun _ _ _ => by
    rw [show spA.inv.asmOut = none from rfl, show spA.inv.asmIn = [] from rfl]
    simp [HDLProof.Sym.asmBit, HDLProof.Sym.inAsmOK]
  have hgB : ∀ n, GoodR B spB (StateM.denote RefMapF2.M2alt.s0) insB n := fun _ _ _ => by
    rw [show spB.inv.asmOut = none from rfl, show spB.inv.asmIn = [] from rfl]
    simp [HDLProof.Sym.asmBit, HDLProof.Sym.inAsmOK]
  have hstart := start_any RefMapF2.V2par.checked.passes RefMapF2.M2alt.checked.passes hs
    hinsA hinsB (hgA _) (hgB _)
    (fun k hk => by
      have hk' : k < 2 := hk
      rcases (show k = 0 ∨ k = 1 by omega) with rfl | rfl <;> exact Or.inl ⟨0, rfl, rfl⟩)
  exact refmap_compose_any RefMapF2.V2par.checked.passes RefMapF2.M2alt.checked.passes
    RefMapF2.I2two.checked.passes hsF hs hinsA hinsB hgA hgB hstart hEA hEB

abbrev A' := RefMapF2.F2par.DI
abbrev spA' := RefMapF2.F2par.spec

theorem same_streams_mixed {insA insB : Nat → RuntimeInput}
    (hinsA : ∀ n, (insA n).toList.map BV.width = spA'.inv.inW)
    (hinsB : ∀ n, (insB n).toList.map BV.width = spB.inv.inW)
    {E : Theory.Env Nat (List Int) (List Int)}
    (hEA : ImplObeysR A' spA' (StateM.denote RefMapF2.F2par.s0) insA E)
    (hEB : ImplObeysR B spB (StateM.denote RefMapF2.M2alt.s0) insB E) :
    ∀ nA nB x, Theory.PrefixAgree (implStreamR A' spA' (StateM.denote RefMapF2.F2par.s0) insA x nA)
      (implStreamR B spB (StateM.denote RefMapF2.M2alt.s0) insB x nB) := by
  have hsF : SameSpec RefMapF2.F2two.spec spA' := ⟨rfl, rfl, rfl⟩
  have hs : SameSpec spA' spB := ⟨rfl, rfl, rfl⟩
  have hgA : ∀ n, GoodR A' spA' (StateM.denote RefMapF2.F2par.s0) insA n := fun _ _ _ => by
    rw [show spA'.inv.asmOut = none from rfl, show spA'.inv.asmIn = [] from rfl]
    simp [HDLProof.Sym.asmBit, HDLProof.Sym.inAsmOK]
  have hgB : ∀ n, GoodR B spB (StateM.denote RefMapF2.M2alt.s0) insB n := fun _ _ _ => by
    rw [show spB.inv.asmOut = none from rfl, show spB.inv.asmIn = [] from rfl]
    simp [HDLProof.Sym.asmBit, HDLProof.Sym.inAsmOK]
  have hstart := start_any RefMapF2.F2par.checked.passes RefMapF2.M2alt.checked.passes hs
    hinsA hinsB (hgA _) (hgB _)
    (fun k hk => by
      have hk' : k < 2 := hk
      rcases (show k = 0 ∨ k = 1 by omega) with rfl | rfl <;> exact Or.inl ⟨0, rfl, rfl⟩)
  exact refmap_compose_any RefMapF2.F2par.checked.passes RefMapF2.M2alt.checked.passes
    RefMapF2.F2two.checked.passes hsF hs hinsA hinsB hgA hgB hstart hEA hEB

#print axioms same_streams_any
#print axioms same_streams_mixed

end RefMapDemoAny
EOF2
lean_c "$T/ComposeAny.lean" > "$T/ComposeAny.out" 2>&1 || { tail -5 "$T/ComposeAny.out"; echo "FAIL: composition across routes"; exit 1; }
ax_of() { tr '\n' ' ' < "$1" | grep -o "'$2' depends on axioms: \[[^]]*\]" | tr -s ' '; }
[[ "$(ax_of "$T/ComposeAny.out" RefMapDemoAny.same_streams_any)" == "'RefMapDemoAny.same_streams_any' depends on axioms: [propext, Classical.choice, Quot.sound, RefMapF2.I2two.verdict._native.native_decide.ax_1_1, RefMapF2.M2alt.verdict._native.native_decide.ax_1_1, RefMapF2.V2par.verdict._native.native_decide.ax_1_1]" ]] \
  || { cat "$T/ComposeAny.out"; echo "FAIL: same_streams_any axioms"; exit 1; }
[[ "$(ax_of "$T/ComposeAny.out" RefMapDemoAny.same_streams_mixed)" == "'RefMapDemoAny.same_streams_mixed' depends on axioms: [propext, Classical.choice, Quot.sound, RefMapF2.F2par.verdict._native.native_decide.ax_1_1, RefMapF2.F2two.verdict._native.native_decide.ax_1_1, RefMapF2.M2alt.verdict._native.native_decide.ax_1_1]" ]] \
  || { cat "$T/ComposeAny.out"; echo "FAIL: same_streams_mixed axioms"; exit 1; }
echo "ok: composition across routes (vc, vc+fp, ir) and statement forms kernel-checked; axioms: standard + the verdicts' native_decide"
# F1 files on Lean literals (`lit`, formats/refmap.md): the file imports the literal module lhd
# wrote beside each certificate and defines DI/DS as its constant; two #guards tie the literal to
# the certificate file and to the certificate the run checked. lhd's module imports
# Compiler.CompileDesign (Mathlib) and the compiler's theorems: the test builds its certificate
# half (cert_module.py: lhd's definition, its import redirected to CertIOCodec) against
# .olean-dev, under the module's name.
LT="$OUT/lit"
mkdir -p "$LT/src" "$LT/ok" "$LT/bad/src" "$LT/swap/thm" "$LT/swap/acc2_lean" "$LT/swap/accS_lean"
# <literal module> <out> [cert_module.py options]: its certificate half
cut_lit() { python3 "$ROOT/pass/lean/Exporter/DesignCert/scripts/cert_module.py" "$@"; }
lean_lit() { # <olean dirs, colon-separated> <lean args...>
  local p=$1; shift
  (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev${p:+:$p}" lean "$@")
}
for d in acc2 accS par alt two; do
  cut_lit "$OUT/${d}_lean/${d}_Lgraph.lean" "$LT/src/${d}_Lgraph.lean" || { echo "FAIL: cut $d"; exit 1; }
done
cut_lit "$OUT/accS_lean/accS_Lgraph.lean" "$LT/src/LitAccS.lean" --namespace LitS \
  || { echo "FAIL: cut LitAccS"; exit 1; }
# a file with no residual boundary or no literal is refused, never cut by a guess
! cut_lit "$OUT/accS.sv" "$LT/none.lean" 2> "$LT/none.err" && [[ ! -e "$LT/none.lean" ]] \
  || { echo "FAIL: cert_module.py cut a file that holds no literal"; exit 1; }
# the wrong literal: acc1's certificate under acc2's module and constant name
cut_lit "$OUT/acc1_lean/acc1_Lgraph.lean" "$LT/bad/src/acc2_Lgraph.lean" --rename acc1_designCert=acc2_designCert \
  || { echo "FAIL: cut the wrong literal"; exit 1; }
for m in acc2_Lgraph accS_Lgraph par_Lgraph alt_Lgraph two_Lgraph LitAccS; do
  lean_lit "" -R "$LT/src" -o "$LT/ok/$m.olean" "$LT/src/$m.lean" > "$LT/$m.out" 2>&1 \
    || { tail -5 "$LT/$m.out"; echo "FAIL: literal module $m"; exit 1; }
done
lean_lit "" -R "$LT/bad/src" -o "$LT/bad/acc2_Lgraph.olean" "$LT/bad/src/acc2_Lgraph.lean" > "$LT/bad.out" 2>&1 \
  || { tail -5 "$LT/bad.out"; echo "FAIL: the wrong literal module"; exit 1; }
# the options are checked before the run: lit needs emit:f1:, litI: an implementation, and a
# literal module named by default must exist
lit_usage() { # <message ERE> <mode> <refmap> args...: exit 2 with the message
  local msg=$1 mode=$2 rm=$3; shift 3
  local log="$OUT/run_$(( ++N )).log" rc
  local file="$OUT/$rm.refmap"
  [[ "$mode" == moore ]] && file="$OUT/$rm"   # the moore mode reads a certificate
  if [[ -n "$SYM_NAT" ]]; then
    "$SYM_NAT/sym_refmap" "$mode" "$file" "$@" "work:$OUT/work_$N" > "$log" 2>&1 && rc=0 || rc=$?
  else
    (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/proof/sym_refmap.lean" \
      "$mode" "$file" "$@" "work:$OUT/work_$N") > "$log" 2>&1 && rc=0 || rc=$?
  fi
  [[ "$rc" == 2 ]] && grep -qE -- "$msg" "$log" && ! grep -q 'RESULT:' "$log" \
    || { tail -4 "$log"; echo "FAIL: $mode $rm $* -- expected exit 2 /$msg/ before the run, got exit $rc"; exit 1; }
  echo "ok: $mode $rm $* -> exit 2 (${msg})"
}
mkdir -p "$OUT/nolit_lean"; cp "$OUT/accS_lean/accS.dcert" "$OUT/accS_lean/accS_io.json" "$OUT/nolit_lean/"
sed 's#^spec accS_lean/#spec nolit_lean/#' "$OUT/accS.refmap" > "$OUT/accS_nolit.refmap"
lit_usage 'give emit:f1:<file>' refmap acc2 "emit:f2:$T/L2acc2.lean" lit
lit_usage 'give emit:f1:<file>' refmap acc2 lit
lit_usage 'litI: specfacts has no implementation' specfacts accS "emit:f1:$T/L1x.lean" "litI:A=B"
lit_usage 'lit: no literal module .*nolit_lean/accS_Lgraph.lean' specfacts accS_nolit "emit:f1:$T/L1x.lean" lit
lit_usage 'is not <module>=<constant>' specfacts accS "emit:f1:$T/L1x.lean" "litS:A"
[[ ! -e "$T/L1x.lean" && ! -e "$T/L2acc2.lean" ]] || { echo "FAIL: a refused lit run wrote a theorem file"; exit 1; }
run1 refmap    "REFINEMENT PROVED" acc2 "emit:f1:$T/L1acc2.lean" lit
has_last '^  literal I: acc2_designCert \(module acc2_Lgraph\), design hash [0-9]+$'
has_last '^  literal S: accS_designCert \(module accS_Lgraph\), design hash [0-9]+$'
run1 specfacts "SPEC FACTS PROVED" accS "emit:f1:$T/L1accS.lean" lit
run1 specfacts "SPEC FACTS PROVED" accS "emit:f1:$T/L1accSn.lean" "litS:LitAccS=LitS.accS_designCert"
run1 refmap    "REFINEMENT PROVED" par  "emit:f1:$T/L1par.lean" lit
run1 refmap    "REFINEMENT PROVED" alt  "emit:f1:$T/L1alt.lean" lit
run1 specfacts "SPEC FACTS PROVED" two  "emit:f1:$T/L1two.lean" lit
f="$T/L1acc2.lean"
for pat in '^import acc2_Lgraph$' '^import accS_Lgraph$' '^import LeanSemanticPrimitives.Compiler.Ckpt$' \
    '^def DI : DesignCert := acc2_designCert$' '^def DS : DesignCert := accS_designCert$' \
    '^def certI : String := include_str "../acc2_lean/acc2.dcert"$' \
    '^#guard Compiler.CertIO.renderCert DI == certI.toUTF8$' '^#guard Compiler.Ckpt.designHash DI == [0-9]+$' \
    '^#guard Compiler.CertIO.renderCert DS == certS.toUTF8$' '^#guard Compiler.Ckpt.designHash DS == [0-9]+$' \
    '^  literal I: acc2_designCert \(module acc2_Lgraph\), design hash [0-9]+$' \
    '^axiom checked : RefMapChecked 20000 200 20000 200 DI DS spec s0$'; do
  grep -qE -- "$pat" "$f" || { echo "FAIL: L1acc2.lean has no line /$pat/"; exit 1; }
done
! grep -qE 'native_decide|certOf|certReads' "$f" || { echo "FAIL: L1acc2.lean decodes text or uses native_decide"; exit 1; }
grep -q '^def DS : DesignCert := LitS.accS_designCert$' "$T/L1accSn.lean" && grep -q '^import LitAccS$' "$T/L1accSn.lean" \
  || { echo "FAIL: litS: names"; exit 1; }
for f in L1acc2 L1accS L1accSn L1par L1alt L1two; do
  lean_lit "$LT/ok:$T" -R "$T" -o "$T/$f.olean" "$T/$f.lean" > "$T/$f.out" 2>&1 \
    || { tail -5 "$T/$f.out"; echo "FAIL: theorem file $f (literal form)"; exit 1; }
  [[ "$(axioms "$T/$f.out")" == "depends on axioms: [propext, Classical.choice, Quot.sound, checked]" ]] \
    || { cat "$T/$f.out"; echo "FAIL: $f axioms"; exit 1; }
done
echo "ok: F1 files on Lean literals compile, their guards pass; axioms: standard + the named verdict"
# negative controls: a wrong literal (acc1's certificate under acc2's name) fails the build at the
# rendering guard; a certificate file and literal replaced together (acc1's, consistent with each
# other) fail it at the design-hash guard
lean_lit "$LT/bad:$LT/ok:$T" -R "$T" -o "$LT/bad/L1acc2.olean" "$T/L1acc2.lean" > "$LT/bad/L1acc2.out" 2>&1 \
  && { echo "FAIL: the wrong literal built"; exit 1; }
# only_guards <log>: every error in it is a guard's
only_guards() { [[ "$(grep -c 'error:' "$1")" == "$(grep -c 'did not evaluate to `true`' "$1")" ]]; }
grep -q 'renderCert DI == certI.toUTF8' "$LT/bad/L1acc2.out" && only_guards "$LT/bad/L1acc2.out" \
  && [[ ! -e "$LT/bad/L1acc2.olean" ]] \
  || { cat "$LT/bad/L1acc2.out"; echo "FAIL: the wrong literal did not fail at the rendering guard"; exit 1; }
cp "$T/L1acc2.lean" "$LT/swap/thm/"; cp "$OUT/acc1_lean/acc1.dcert" "$LT/swap/acc2_lean/acc2.dcert"
cp "$OUT/accS_lean/accS.dcert" "$LT/swap/accS_lean/"
lean_lit "$LT/bad:$LT/ok:$T" -R "$LT/swap/thm" -o "$LT/swap/L1acc2.olean" "$LT/swap/thm/L1acc2.lean" > "$LT/swap/L1acc2.out" 2>&1 \
  && { echo "FAIL: a swapped certificate and literal built"; exit 1; }
grep -q 'designHash DI ==' "$LT/swap/L1acc2.out" && [[ "$(grep -c 'error:' "$LT/swap/L1acc2.out")" == 1 ]] \
  && only_guards "$LT/swap/L1acc2.out" && [[ ! -e "$LT/swap/L1acc2.olean" ]] \
  || { cat "$LT/swap/L1acc2.out"; echo "FAIL: the swapped pair did not fail at the design-hash guard alone"; exit 1; }
echo "ok: negative controls: a wrong literal fails the rendering guard; a swapped file and literal the design-hash guard"
sed -e 's/import F2par/import L1par/; s/import F2alt/import L1alt/; s/import F2two/import L1two/' \
    -e 's/RefMapF2\.F2par/RefMapF1.L1par/g; s/RefMapF2\.F2alt/RefMapF1.L1alt/g; s/RefMapF2\.F2two/RefMapF1.L1two/g' \
    -e 's/namespace RefMapDemo$/namespace RefMapDemoLit/; s/end RefMapDemo$/end RefMapDemoLit/' "$T/Compose.lean" > "$T/ComposeLit.lean"
lean_lit "$LT/ok:$T" "$T/ComposeLit.lean" > "$T/ComposeLit.out" 2>&1 || { tail -5 "$T/ComposeLit.out"; echo "FAIL: composition (literal form)"; exit 1; }
[[ "$(axioms "$T/ComposeLit.out")" == "depends on axioms: [propext, Classical.choice, Quot.sound, RefMapF1.L1alt.checked, RefMapF1.L1par.checked, RefMapF1.L1two.checked]" ]] \
  || { cat "$T/ComposeLit.out"; echo "FAIL: composition (literal form) axioms"; exit 1; }
echo "ok: composition par/alt on literal F1 files kernel-checked; axioms: standard + the three named verdicts"
echo "PASS: refmap_selftest (routes: $ROUTES)"
